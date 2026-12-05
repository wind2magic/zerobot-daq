/**
 * 数据血缘页面的纯逻辑（无 React、无 DOM、无 fetch）。
 *
 * 约束：
 * - 所有“未知”必须保持未知：服务端给 null/缺字段时返回显式未知文案，
 *   绝不折算成 0、成功或“未使用”。没有消费记录不能显示“0 条已使用”。
 * - 分页合并按 node_id / relation_id 去重，计数一律取服务端 counts；
 *   不从已载入条数推算报告总量（§15.2）。
 * - 陈旧页（query_id / report_sha256 不符）不并入当前报告，也不覆盖元数据。
 * - 纯函数可直接被 `web/test_lineage_ui.mjs` 编译导入，不启动浏览器或后端。
 */

import {
  freshLineageKey,
  isLineageRetryableErrorCode,
  queryExportFilename as exportFilenameFromApi,
  queryExportUrl,
  type LineageCapability,
  type LineageConflictRecord,
  type LineageConflictResolution,
  type LineageCoverage,
  type LineageDirection,
  type LineageEntityRef,
  type LineageExportFormat,
  type LineageImportCreate,
  type LineageImportItem,
  type LineageImportTask,
  type LineageInputRole,
  type LineageItemReason,
  type LineageItemStatus,
  type LineageLimits,
  type LineageNode,
  type LineagePurpose,
  type LineageQueryCounts,
  type LineageQueryCreate,
  type LineageQueryGap,
  type LineageQueryPage,
  type LineageRelationType,
  type LineageTaskState,
  type LineageTruncationReason,
} from "../../api/lineage";
import { SpApiError } from "../../api/models";

/** 导入任务轮询间隔（§15.2：任务 3 秒轮询，终态/离开停止）。 */
export const kImportPollIntervalMs = 3000;

/** 用途过滤顺序固定，避免界面按对象键序抖动。 */
export const kLineagePurposes: LineagePurpose[] = [
  "source",
  "snapshot",
  "declared",
  "train",
  "val",
  "test",
  "deployment",
  "runtime",
];

/** 首版拒绝的用途：界面不提供，请求里出现即报错（§13.2）。 */
export const kRejectedPurposes = ["planning", "diagnostic"] as const;

/** 具名实体类型（entity_ref.named_ref）。 */
export const kNamedEntityKinds = [
  "episode",
  "run",
  "snapshot",
  "review",
  "evaluation",
  "candidate",
  "release",
  "runtime",
  "deployment",
  "service",
] as const;

/** 表单可选的实体类型全集。 */
export type LineageEntityKind =
  | (typeof kNamedEntityKinds)[number]
  | "package"
  | "derived_episode"
  | "annotation"
  | "qc"
  | "checkpoint";

/** 表单实体类型（选择顺序：采集对象 → 平台版本 → 训练/评估 → 发布/运行）。 */
export const kLineageEntityKinds: LineageEntityKind[] = [
  "episode",
  "run",
  "package",
  "derived_episode",
  "annotation",
  "qc",
  "checkpoint",
  "snapshot",
  "review",
  "evaluation",
  "candidate",
  "release",
  "runtime",
  "deployment",
  "service",
];

/** 实体类型的中文标签。 */
export function entityKindLabel(kind: string): string {
  const map: Record<string, string> = {
    episode: "采集 episode",
    run: "训练 run",
    package: "数据包固定版本",
    derived_episode: "派生 episode",
    annotation: "标注固定身份",
    qc: "质检固定身份",
    checkpoint: "训练检查点",
    snapshot: "训练快照",
    review: "审核记录",
    evaluation: "评估记录",
    candidate: "候选模型",
    release: "发布产物",
    runtime: "运行环境",
    deployment: "部署事件",
    service: "服务实例",
  };
  return map[kind] ?? `未识别实体类型（${kind}）`;
}

// ---------------------------------------------------------------------------
// 实体引用表单
// ---------------------------------------------------------------------------

/** 一个输入字段的形态约束。 */
export interface EntityRefFieldSpec {
  key: string;
  label: string;
  /** text = 外部业务身份；contract_id = 32hex；integer；digest = 64hex。 */
  kind: "text" | "contract_id" | "integer" | "digest";
  required: boolean;
  min?: number;
  placeholder?: string;
  help?: string;
}

/**
 * 按实体类型给出精确身份输入项。
 *
 * 不提供“取最新版本”的入口：省略版本会被服务端拒绝，界面也不猜。
 *
 * @param kind 实体类型。
 * @returns 字段规格数组（顺序即界面顺序）。
 */
export function entityRefFields(kind: string): EntityRefFieldSpec[] {
  const digest: EntityRefFieldSpec = {
    key: "digest",
    label: "摘要（sha256，可选断言）",
    kind: "digest",
    required: false,
    placeholder: "64 位小写十六进制",
  };
  if ((kNamedEntityKinds as readonly string[]).includes(kind)) {
    return [
      {
        key: "id",
        label: "精确业务 ID",
        kind: "text",
        required: true,
        placeholder: kind === "episode" ? "robot_007/batch-a/attempt-000001" : "稳定业务身份",
        help: "不接受昵称，也不会解析成 latest。",
      },
      digest,
    ];
  }
  switch (kind) {
    case "package":
      return [
        { key: "id", label: "package_id", kind: "contract_id", required: true },
        { key: "version", label: "固定版本", kind: "integer", required: true, min: 1 },
        digest,
      ];
    case "derived_episode":
      return [
        { key: "id", label: "派生包 ID", kind: "contract_id", required: true },
        { key: "version", label: "固定版本", kind: "integer", required: true, min: 1 },
        { key: "episode_index", label: "集号", kind: "integer", required: true, min: 0 },
        digest,
      ];
    case "annotation":
    case "qc":
      return [
        { key: "id", label: "固定身份 ID", kind: "contract_id", required: true },
        { key: "version", label: "固定版本", kind: "integer", required: true, min: 1 },
        { key: "episode_index", label: "集号", kind: "integer", required: true, min: 0 },
        {
          key: "digest",
          label: "摘要（必填）",
          kind: "digest",
          required: true,
          help: "标注/QC 只按固定身份与摘要定位，不能只给版本。",
        },
      ];
    case "checkpoint":
      return [
        { key: "run_id", label: "run_id", kind: "text", required: true },
        { key: "attempt_id", label: "attempt_id", kind: "text", required: true },
        { key: "step", label: "step", kind: "integer", required: true, min: 0 },
        { key: "digest", label: "检查点清单摘要（必填）", kind: "digest", required: true },
      ];
    default:
      return [];
  }
}

/** 表单校验错误。 */
export interface LineageFieldError {
  field: string;
  message: string;
}

/** 实体引用解析结果。 */
export type EntityRefParseResult =
  | { ok: true; ref: LineageEntityRef }
  | { ok: false; errors: LineageFieldError[] };

const kControlChars = /[\u0000-\u001f\u007f]/;

/** 业务身份：1–256 字符，无控制字符（不强制 32hex）。 */
function validateBusinessId(strValue: string): string | null {
  const strTrimmed = strValue.trim();
  if (!strTrimmed) return "必填";
  if (strTrimmed.length > 256) return "长度必须在 1–256 字符之间";
  if (kControlChars.test(strTrimmed)) return "不能包含控制字符";
  return null;
}

/** 契约 ID：32 位小写十六进制。 */
function validateContractId(strValue: string): string | null {
  const strTrimmed = strValue.trim();
  if (!strTrimmed) return "必填";
  if (!/^[0-9a-f]{32}$/.test(strTrimmed)) return "必须是 32 位小写十六进制";
  return null;
}

/** 摘要：64 位小写十六进制。 */
function validateDigest(strValue: string): string | null {
  const strTrimmed = strValue.trim();
  if (!/^[0-9a-f]{64}$/.test(strTrimmed)) return "必须是 64 位小写十六进制 sha256";
  return null;
}

/**
 * 解析非负整数输入。
 *
 * @param strValue 原始输入。
 * @param nMin 允许的最小值。
 * @returns 数值或错误文案。
 */
function parseInteger(strValue: string, nMin: number): number | string {
  const strTrimmed = strValue.trim();
  if (!/^(0|[1-9][0-9]*)$/.test(strTrimmed)) return "必须是非负整数";
  const nValue = Number(strTrimmed);
  if (!Number.isSafeInteger(nValue)) return "数值超出安全整数范围";
  if (nValue < nMin) return `必须不小于 ${nMin}`;
  return nValue;
}

/**
 * 把表单输入解析成严格实体引用。
 *
 * @param kind 实体类型。
 * @param values 字段值（缺省按空串处理）。
 * @returns `{ok:true,ref}` 或逐字段错误；不会自动补默认版本/摘要。
 */
export function parseEntityRef(
  kind: string,
  values: Record<string, string | undefined>,
): EntityRefParseResult {
  const errors: LineageFieldError[] = [];
  const strValue = (strKey: string): string => values[strKey] ?? "";
  const readBusiness = (strKey: string): string => {
    const strError = validateBusinessId(strValue(strKey));
    if (strError !== null) errors.push({ field: strKey, message: strError });
    return strValue(strKey).trim();
  };
  const readContractId = (strKey: string): string => {
    const strError = validateContractId(strValue(strKey));
    if (strError !== null) errors.push({ field: strKey, message: strError });
    return strValue(strKey).trim();
  };
  const readInteger = (strKey: string, nMin: number): number => {
    const result = parseInteger(strValue(strKey), nMin);
    if (typeof result === "string") errors.push({ field: strKey, message: result });
    return typeof result === "number" ? result : 0;
  };
  const readDigest = (strKey: string, bRequired: boolean): string | undefined => {
    const strTrimmed = strValue(strKey).trim();
    if (!strTrimmed) {
      if (bRequired) errors.push({ field: strKey, message: "必填" });
      return undefined;
    }
    const strError = validateDigest(strTrimmed);
    if (strError !== null) errors.push({ field: strKey, message: strError });
    return strTrimmed;
  };

  if ((kNamedEntityKinds as readonly string[]).includes(kind)) {
    const strId = readBusiness("id");
    const strDigest = readDigest("digest", false);
    if (errors.length > 0) return { ok: false, errors };
    return {
      ok: true,
      ref: {
        kind: kind as (typeof kNamedEntityKinds)[number],
        id: strId,
        ...(strDigest !== undefined ? { digest: strDigest } : {}),
      },
    };
  }
  switch (kind) {
    case "package": {
      const strId = readContractId("id");
      const nVersion = readInteger("version", 1);
      const strDigest = readDigest("digest", false);
      if (errors.length > 0) return { ok: false, errors };
      return {
        ok: true,
        ref: {
          kind: "package",
          id: strId,
          version: nVersion,
          ...(strDigest !== undefined ? { digest: strDigest } : {}),
        },
      };
    }
    case "derived_episode": {
      const strId = readContractId("id");
      const nVersion = readInteger("version", 1);
      const nEpisodeIndex = readInteger("episode_index", 0);
      const strDigest = readDigest("digest", false);
      if (errors.length > 0) return { ok: false, errors };
      return {
        ok: true,
        ref: {
          kind: "derived_episode",
          id: strId,
          version: nVersion,
          episode_index: nEpisodeIndex,
          ...(strDigest !== undefined ? { digest: strDigest } : {}),
        },
      };
    }
    case "annotation":
    case "qc": {
      const strId = readContractId("id");
      const nVersion = readInteger("version", 1);
      const nEpisodeIndex = readInteger("episode_index", 0);
      const strDigest = readDigest("digest", true);
      if (errors.length > 0) return { ok: false, errors };
      return {
        ok: true,
        ref: {
          kind: kind as "annotation" | "qc",
          id: strId,
          version: nVersion,
          episode_index: nEpisodeIndex,
          digest: strDigest as string,
        },
      };
    }
    case "checkpoint": {
      const strRunId = readBusiness("run_id");
      const strAttemptId = readBusiness("attempt_id");
      const nStep = readInteger("step", 0);
      const strDigest = readDigest("digest", true);
      if (errors.length > 0) return { ok: false, errors };
      return {
        ok: true,
        ref: {
          kind: "checkpoint",
          run_id: strRunId,
          attempt_id: strAttemptId,
          step: nStep,
          digest: strDigest as string,
        },
      };
    }
    default:
      return { ok: false, errors: [{ field: "kind", message: `未支持的实体类型（${kind}）` }] };
  }
}

// ---------------------------------------------------------------------------
// 查询表单
// ---------------------------------------------------------------------------

/** 查询表单的原始输入（全部为字符串，便于直接绑定 input）。 */
export interface QueryFormInput {
  kind: LineageEntityKind;
  refValues: Record<string, string>;
  direction: LineageDirection;
  /** 勾选的用途；空数组表示“全部”（请求省略 purposes）。 */
  purposes: string[];
  maxDepth: string;
  maxNodes: string;
  maxEdges: string;
  limit: string;
  asOf: string;
  /** 服务端支持的类型（capability.supported_kinds）；缺省不限制。 */
  supportedKinds?: string[];
  /** 服务端限制；缺省使用 Schema 硬上限。 */
  limits?: LineageLimits | null;
}

/** 查询构造结果。 */
export type QueryBuildResult =
  | { ok: true; direction: LineageDirection; body: LineageQueryCreate }
  | { ok: false; errors: LineageFieldError[] };

/**
 * 由表单构造 query_create。
 *
 * - 空白的可选整数项直接省略：`as_of_registration_seq` 省略表示最新已提交水位，
 *   补 0 会被解读成“空图”，两者不是同一语义。
 * - 用途全不选 = 全部（省略 purposes）；出现 planning/diagnostic 直接报错。
 * - 数值在发送前按 capability.limits（缺省按 Schema 上限）校验。
 *
 * @param input 表单输入。
 * @returns 请求体或逐字段错误。
 */
export function buildQueryCreate(input: QueryFormInput): QueryBuildResult {
  const errors: LineageFieldError[] = [];
  const refResult = parseEntityRef(input.kind, input.refValues);
  if (!refResult.ok) errors.push(...refResult.errors);
  if (input.supportedKinds && input.supportedKinds.length > 0 && !input.supportedKinds.includes(input.kind)) {
    errors.push({
      field: "kind",
      message: `本服务不支持该实体类型（支持：${input.supportedKinds.join("、")}）`,
    });
  }
  const limits = input.limits ?? null;
  const nMaxDepth = limits ? limits.max_depth : 32;
  const nMaxNodes = limits ? limits.max_nodes : 5000;
  const nMaxEdges = limits ? limits.max_edges : 20000;

  const readOptionalInteger = (
    strField: keyof QueryFormInput,
    strLabel: string,
    nMin: number,
    nMax: number,
  ): number | undefined => {
    const strRaw = String(input[strField] ?? "").trim();
    if (!strRaw) return undefined;
    const result = parseInteger(strRaw, nMin);
    if (typeof result === "string") {
      errors.push({ field: String(strField), message: `${strLabel}${result}` });
      return undefined;
    }
    if (result > nMax) {
      errors.push({ field: String(strField), message: `${strLabel}不能大于 ${nMax}` });
      return undefined;
    }
    return result;
  };

  const nMaxDepthValue = readOptionalInteger("maxDepth", "最大深度", 1, nMaxDepth);
  const nMaxNodesValue = readOptionalInteger("maxNodes", "节点上限", 1, nMaxNodes);
  const nMaxEdgesValue = readOptionalInteger("maxEdges", "边上限", 1, nMaxEdges);
  const nLimitValue = readOptionalInteger("limit", "每页条数", 1, 200);
  const nAsOfValue = readOptionalInteger("asOf", "历史水位", 0, Number.MAX_SAFE_INTEGER);

  const purposes: LineagePurpose[] = [];
  for (const strPurpose of input.purposes) {
    if ((kRejectedPurposes as readonly string[]).includes(strPurpose)) {
      errors.push({ field: "purposes", message: `首版不支持用途 ${strPurpose}` });
      continue;
    }
    if (!(kLineagePurposes as readonly string[]).includes(strPurpose)) {
      errors.push({ field: "purposes", message: `未识别的用途（${strPurpose}）` });
      continue;
    }
    if (!purposes.includes(strPurpose as LineagePurpose)) {
      purposes.push(strPurpose as LineagePurpose);
    }
  }

  if (errors.length > 0 || !refResult.ok) {
    return { ok: false, errors };
  }
  // 按固定顺序发送，保证同一选择的请求体与幂等键稳定。
  const orderedPurposes = kLineagePurposes.filter((purpose) => purposes.includes(purpose));
  const body: LineageQueryCreate = { root: refResult.ref };
  if (orderedPurposes.length > 0) body.purposes = orderedPurposes;
  if (nMaxDepthValue !== undefined) body.max_depth = nMaxDepthValue;
  if (nMaxNodesValue !== undefined) body.max_nodes = nMaxNodesValue;
  if (nMaxEdgesValue !== undefined) body.max_edges = nMaxEdgesValue;
  if (nLimitValue !== undefined) body.limit = nLimitValue;
  if (nAsOfValue !== undefined) body.as_of_registration_seq = nAsOfValue;
  return { ok: true, direction: input.direction, body };
}

/** 查找某个字段的第一条错误文案。 */
export function fieldError(errors: LineageFieldError[], strField: string): string | null {
  return errors.find((error) => error.field === strField)?.message ?? null;
}

// ---------------------------------------------------------------------------
// 导入表单（§11.1 import_create）
// ---------------------------------------------------------------------------

/** 导入创建表单的原始输入。 */
export interface ImportFormInput {
  packageId: string;
  version: string;
  manifestDigest: string;
  indexPath: string;
  indexSha256: string;
  manifestPath: string;
  manifestSha256: string;
  transferId: string;
}

/** 导入创建结果。 */
export type ImportBuildResult =
  | { ok: true; body: LineageImportCreate }
  | { ok: false; errors: LineageFieldError[] };

/**
 * 校验交接目录内的相对路径（与 Schema $defs/path 一致）。
 *
 * 拒绝绝对路径、上跳、反斜杠、冒号、控制字符、空段与重复斜杠；
 * 编码不能代替校验：`..` 编码后仍是 `..`。
 *
 * @param strPath 原始路径。
 * @returns 错误文案；合法时为 null。
 */
export function validateRelativePath(strPath: string): string | null {
  if (!strPath) return "必填";
  if (strPath.length > 1024) return "长度必须在 1–1024 字符之间";
  if (strPath.startsWith("/")) return "必须是相对路径（不能以 / 开头）";
  const vSegments = strPath.split("/");
  for (const strSegment of vSegments) {
    if (!strSegment) return "不能有空路径段（含结尾 /）";
    if (strSegment === "." || strSegment === "..") return "不能包含 . 或 .. 路径段";
    if (/[\u0000-\u001f\u007f\\/:]/.test(strSegment)) {
      return "不能包含控制字符、反斜杠、冒号或空段";
    }
  }
  return null;
}

/**
 * 由表单构造 import_create。
 *
 * - 源引用必须固定 package_id/version/manifest_digest；
 * - 索引与交接清单各给路径与摘要；
 * - transfer_id 是外部业务身份，不是文件名。
 *
 * @param input 表单输入。
 * @returns 请求体或逐字段错误。
 */
export function buildImportCreate(input: ImportFormInput): ImportBuildResult {
  const errors: LineageFieldError[] = [];
  const strPackageId = input.packageId.trim();
  if (!/^[0-9a-f]{32}$/.test(strPackageId)) {
    errors.push({ field: "packageId", message: "必须是 32 位小写十六进制 package_id" });
  }
  const nVersionResult = parseInteger(input.version, 1);
  if (typeof nVersionResult === "string") {
    errors.push({ field: "version", message: `固定版本${nVersionResult}` });
  }
  const strManifestDigest = input.manifestDigest.trim();
  if (!/^[0-9a-f]{64}$/.test(strManifestDigest)) {
    errors.push({ field: "manifestDigest", message: "必须是 64 位小写十六进制 manifest_digest" });
  }
  const strIndexPath = input.indexPath;
  const strIndexPathError = validateRelativePath(strIndexPath);
  if (strIndexPathError !== null) errors.push({ field: "indexPath", message: strIndexPathError });
  const strIndexSha = input.indexSha256.trim();
  if (!/^[0-9a-f]{64}$/.test(strIndexSha)) {
    errors.push({ field: "indexSha256", message: "必须是 64 位小写十六进制索引摘要" });
  }
  const strManifestPath = input.manifestPath;
  const strManifestPathError = validateRelativePath(strManifestPath);
  if (strManifestPathError !== null) {
    errors.push({ field: "manifestPath", message: strManifestPathError });
  }
  const strManifestSha = input.manifestSha256.trim();
  if (!/^[0-9a-f]{64}$/.test(strManifestSha)) {
    errors.push({ field: "manifestSha256", message: "必须是 64 位小写十六进制交接清单摘要" });
  }
  const strTransferId = input.transferId.trim();
  const strTransferError = validateBusinessId(strTransferId);
  if (strTransferError !== null) {
    errors.push({ field: "transferId", message: strTransferError });
  }
  if (errors.length > 0) return { ok: false, errors };
  return {
    ok: true,
    body: {
      source_ref: {
        package_id: strPackageId,
        version: nVersionResult as number,
        manifest_digest: strManifestDigest,
      },
      index_path: strIndexPath,
      index_sha256: strIndexSha,
      transfer_manifest_path: strManifestPath,
      transfer_manifest_sha256: strManifestSha,
      transfer_id: strTransferId,
    },
  };
}

/**
 * 合并导入任务列表（同 import_id 以后到的读取覆盖）。
 *
 * 列表游标绑定项目与创建水位；轮询只刷新已载入条目，不重置分页。
 *
 * @param vCurrent 当前列表。
 * @param vIncoming 新读到的任务。
 * @returns 按 (created_at, import_id) 升序的新数组。
 */
export function mergeImportTasks(
  vCurrent: LineageImportTask[],
  vIncoming: LineageImportTask[],
): LineageImportTask[] {
  const mapTasks = new Map(vCurrent.map((task) => [task.import_id, task]));
  for (const task of vIncoming) mapTasks.set(task.import_id, task);
  return [...mapTasks.values()].sort((a, b) => {
    const strCmp = String(a.created_at).localeCompare(String(b.created_at));
    return strCmp !== 0 ? strCmp : a.import_id.localeCompare(b.import_id);
  });
}

/**
 * 判断一条已载入任务在新过滤条件下是否仍然可见。
 *
 * 轮询与过期响应都按 import_id 逐条落地，因此必须先判断"它还在不在当前视图里"：
 * 否则一个刚转到 SUCCEEDED 的任务会把只显示 RUNNING 的列表悄悄塞回一行，或者状态
 * 过滤切换后旧响应把上一视图的行合并回来。
 *
 * @param strStateFilter 当前 state 过滤（空串表示不过滤）。
 * @param state 该任务最新的服务端状态（尚未读到新状态时用已载入状态）。
 * @returns true 表示应保留/落到当前列表。
 */
export function keepsTaskUnderFilter(
  strStateFilter: "" | string,
  state: LineageTaskState | string,
): boolean {
  if (strStateFilter === "") return true;
  return state === strStateFilter;
}

/**
 * 逐条应用轮询结果：只更新仍在列表里的任务，已离开过滤条件的行被移除。
 *
 * 与 `mergeImportTasks` 的区别：那个是"列表重读 + 追加下一页"的合并，这个只改已载入
 * 条目的字段，不新增行、不改动分页游标。
 *
 * 必须按 revision 取新：单飞只保证同一时刻一轮在途，不能阻止这一轮与分页重读、
 * 其他刷新路径返回的**更旧**响应晚到。一条 `RUNNING rev4` 落到已到 `rev5` 的行上会
 * 把界面和过滤判定一起降级（甚至把已转终态的行塞回 RUNNING 视图），所以这里逐条
 * 复用 `applyPolledTask` 的"只接受 revision 不倒退"规则，再做过滤判断：
 * 过滤依据是**实际采用**的那条状态，而不是本轮读到的那条。
 *
 * @param vCurrent 已载入任务。
 * @param vPolled 本轮读到的任务更新（来自 GET imports/{id}）。
 * @param strStateFilter 当前 state 过滤。
 * @returns 新数组；已不满足过滤的任务被移除，顺序保持不变。
 */
export function applyPolledTasks(
  vCurrent: LineageImportTask[],
  vPolled: LineageImportTask[],
  strStateFilter: "" | string,
): LineageImportTask[] {
  if (vPolled.length === 0) return vCurrent;
  const mapPolled = new Map(vPolled.map((task) => [task.import_id, task]));
  const vNext: LineageImportTask[] = [];
  for (const task of vCurrent) {
    // 误差方向安全：旧响应被拒时退回已载入的 task（其 revision 必然不更旧）。
    const next = (mapPolled.has(task.import_id)
      ? applyPolledTask(task, mapPolled.get(task.import_id) as LineageImportTask)
      : task) as LineageImportTask;
    if (keepsTaskUnderFilter(strStateFilter, next.state)) vNext.push(next);
  }
  return vNext;
}

/**
 * 逐条应用详情页轮询结果（不走过滤条件，但拒绝 revision 倒退的迟到响应）。
 *
 * @param current 已展示任务。
 * @param next 本次读到的任务。
 * @returns 应当展示的任务；`next` 比 `current` 旧时保留 `current`。
 */
export function applyPolledTask(
  current: LineageImportTask | null,
  next: LineageImportTask,
): LineageImportTask | null {
  if (current === null) return next;
  if (current.import_id !== next.import_id) return current;
  if (next.revision < current.revision) return current;
  return { ...current, ...next };
}

// ---------------------------------------------------------------------------
// 能力开关（§11.1 / §15.2）
// ---------------------------------------------------------------------------

/** 能力状态：加载中/可用/已关闭/无法读取。 */
export type CapabilityState = "loading" | "ready" | "disabled" | "unavailable";

/** 能力视图：把 capability 与请求错误收敛成唯一的界面判断。 */
export interface CapabilityStatus {
  state: CapabilityState;
  enabled: boolean;
  /** 关闭/不可用时的原因；可用时为 null。 */
  reason: string | null;
  supportedKinds: string[];
  /** 服务端命令版本（capability.command_version，本版为 11）。 */
  commandVersion: number | null;
  registrationSeq: number | null;
  indexWatermark: number | null;
  /** 索引水位落后于登记水位：查询可能 503 lineage_index_not_ready。 */
  indexLagging: boolean;
  backfillState: string | null;
  limits: LineageLimits | null;
  /** 是否允许发起新查询。 */
  canQuery: boolean;
  /** 是否允许创建导入任务（还要求 external_import）。 */
  canImport: boolean;
  /** 不能创建导入任务的原因；可用时为 null。 */
  importReason: string | null;
  /** 关闭时仍允许取消历史任务（§11.1）。 */
  canCancel: boolean;
  /** 关闭时历史任务/证据/报告仍可读。 */
  historyAvailable: boolean;
  /** 可用的最高查询水位提示（索引水位）；未知时为 null。 */
  queryWatermarkLimit: number | null;
}

/**
 * 由 capability 或读取错误得到页面判断。
 *
 * 读不到能力（error）与“能力已关闭”是两种状态：前者不做任何新写操作，
 * 也不把历史入口当成可用能力；后者保留历史入口并允许取消任务。
 *
 * @param capability 已读取的能力；未完成时为 null。
 * @param error 读取错误；无错误传 null。
 * @returns 统一的能力视图。
 */
export function capabilityStatus(
  capability: LineageCapability | null,
  error: unknown,
): CapabilityStatus {
  if (error !== null && error !== undefined) {
    return {
      state: "unavailable",
      enabled: false,
      reason: `无法读取血缘能力：${describeUnknown(error)}`,
      supportedKinds: [],
      commandVersion: null,
      registrationSeq: null,
      indexWatermark: null,
      indexLagging: false,
      backfillState: null,
      limits: null,
      canQuery: false,
      canImport: false,
      importReason: `无法读取血缘能力：${describeUnknown(error)}`,
      canCancel: false,
      historyAvailable: false,
      queryWatermarkLimit: null,
    };
  }
  if (capability === null) {
    return {
      state: "loading",
      enabled: false,
      reason: null,
      supportedKinds: [],
      commandVersion: null,
      registrationSeq: null,
      indexWatermark: null,
      indexLagging: false,
      backfillState: null,
      limits: null,
      canQuery: false,
      canImport: false,
      importReason: null,
      canCancel: false,
      historyAvailable: false,
      queryWatermarkLimit: null,
    };
  }
  const bEnabled = capability.enabled;
  const bLagging = capability.index_watermark < capability.registration_seq;
  return {
    state: bEnabled ? "ready" : "disabled",
    enabled: bEnabled,
    reason: bEnabled
      ? null
      : "血缘能力已关闭：不能新建导入或新查询；历史任务、证据与报告仍可读取，取消任务与清理报告仍可用。",
    supportedKinds: [...capability.supported_kinds],
    commandVersion: capability.command_version,
    registrationSeq: capability.registration_seq,
    indexWatermark: capability.index_watermark,
    indexLagging: bLagging,
    backfillState: capability.backfill_state,
    limits: capability.limits,
    canQuery: bEnabled,
    canImport: bEnabled && capability.external_import,
    importReason: !bEnabled
      ? "血缘能力已关闭：不能创建新的导入任务。"
      : !capability.external_import
        ? "本项目未开启外部导入（external_import=false）：只能读取历史任务。"
        : null,
    canCancel: true,
    historyAvailable: true,
    queryWatermarkLimit: bEnabled ? capability.index_watermark : null,
  };
}

/** 错误文案兜底（不依赖具体异常类型，保持本模块无副作用）。 */
function describeUnknown(error: unknown): string {
  if (error instanceof Error) return error.message;
  return String(error);
}

// ---------------------------------------------------------------------------
// 报告分页合并
// ---------------------------------------------------------------------------

/** 合并后的固定报告视图：只代表“已载入的页”，不代表完整报告。 */
export interface MergedQueryReport {
  queryId: string;
  projectId: string;
  direction: LineageDirection;
  root: LineageEntityRef;
  purposes: LineagePurpose[];
  asOfRegistrationSeq: number;
  observedAt: string;
  nodes: LineageNode[];
  edges: LineageQueryPage["edges"];
  gaps: LineageQueryGap[];
  impacts: LineageQueryPage["impacts"];
  coverage: LineageCoverage;
  counts: LineageQueryCounts;
  truncated: boolean;
  truncationReasons: LineageTruncationReason[];
  /**
   * 报告 revision（query_page 的必需字段，服务端 CAS 依据）。
   *
   * 报告发布后固定，同一次查询的每一页都应给出同一个 revision；不一致说明跨了
   * 报告代次（迟到页/同 id 重发），此时置 null —— 宁可不让清理发 CAS，也不拿
   * 猜测的 revision 去算 expected_revision。清理 409 时由服务端 current_revision 覆盖。
   */
  revision: number | null;
  reportSha256: string;
  availabilityItems: LineageQueryPage["availability_overlay"]["items"];
  availabilityCheckedAt: string;
  nextCursor: string | null;
  hasNextPage: boolean;
  loadedPages: number;
  ignoredPages: number;
}

/** 递归按键序稳定序列化（数组保序）。 */
export function canonicalJsonKey(value: unknown): string {
  if (value === null || typeof value !== "object") return JSON.stringify(value) ?? "null";
  if (Array.isArray(value)) return `[${value.map(canonicalJsonKey).join(",")}]`;
  const entries = Object.entries(value as Record<string, unknown>)
    .filter(([, entryValue]) => entryValue !== undefined)
    .sort(([strA], [strB]) => (strA < strB ? -1 : strA > strB ? 1 : 0));
  return `{${entries
    .map(([strKey, entryValue]) => `${JSON.stringify(strKey)}:${canonicalJsonKey(entryValue)}`)
    .join(",")}}`;
}

/**
 * impact 的最短路径去重键（§13.2）。
 *
 * 键 = (终点实体, classification, training_basis, runtime_basis, is_inherited, input_roles 集合)；
 * 不含 path —— 同一终点同一状态只保留一条最短路径。
 */
export function impactDedupeKey(impact: LineageQueryPage["impacts"][number]): string {
  const roles = [...impact.input_roles].sort();
  return canonicalJsonKey({
    entity: impact.entity,
    classification: impact.classification,
    training_basis: impact.training_basis,
    runtime_basis: impact.runtime_basis,
    is_inherited: impact.is_inherited,
    input_roles: roles,
  });
}

/** gap 去重键：code + node_id + evidence_id。 */
export function gapDedupeKey(gap: LineageQueryGap): string {
  return canonicalJsonKey({
    code: gap.code,
    node_id: gap.node_id,
    evidence_id: gap.evidence_id,
  });
}

/**
 * 合并固定报告的若干页。
 *
 * - 以第一页为报告身份（query_id/report_sha256/水位/条件）。
 * - 后续页的 query_id 或 report_sha256 与第一页不符时整页丢弃并计数：
 *   它们属于另一次查询（切换报告/项目后的迟到响应），不能混入当前表。
 * - nodes/edges/gaps/impacts 逐项去重；counts 与 truncated 始终取服务端元数据，
 *   不从已载入条数推算。
 *
 * @param pages 按读取顺序排列的页面。
 * @returns 合并视图。
 * @throws Error 页面为空。
 */
export function mergeQueryPages(pages: LineageQueryPage[]): MergedQueryReport {
  if (pages.length === 0) throw new Error("mergeQueryPages 需要至少一页");
  const first = pages[0];
  const mapNodes = new Map<string, LineageNode>();
  const mapEdges = new Map<string, LineageQueryPage["edges"][number]>();
  const mapGaps = new Map<string, LineageQueryGap>();
  const mapImpacts = new Map<string, LineageQueryPage["impacts"][number]>();
  const mapAvailability = new Map<string, LineageQueryPage["availability_overlay"]["items"][number]>();
  let nIgnored = 0;
  let nLoaded = 0;
  let strNextCursor: string | null = first.next_cursor;
  let bHasNextPage = first.has_next_page;
  // 报告 revision 是 CAS 依据：只接受已载入页一致的正整数，否则置 null。
  let nRevision: number | null = null;
  let bRevisionValid = true;

  for (const page of pages) {
    if (page.query_id !== first.query_id || page.report_sha256 !== first.report_sha256) {
      nIgnored += 1;
      continue;
    }
    nLoaded += 1;
    const nPageRevision = page.revision;
    if (!Number.isSafeInteger(nPageRevision) || nPageRevision < 1) {
      bRevisionValid = false;
    } else if (nRevision === null) {
      nRevision = nPageRevision;
    } else if (nRevision !== nPageRevision) {
      bRevisionValid = false;
    }
    for (const node of page.nodes) {
      if (!mapNodes.has(node.node_id)) mapNodes.set(node.node_id, node);
    }
    for (const edge of page.edges) {
      if (!mapEdges.has(edge.relation_id)) mapEdges.set(edge.relation_id, edge);
    }
    for (const gap of page.gaps) {
      const strKey = gapDedupeKey(gap);
      if (!mapGaps.has(strKey)) mapGaps.set(strKey, gap);
    }
    for (const impact of page.impacts) {
      const strKey = impactDedupeKey(impact);
      if (!mapImpacts.has(strKey)) mapImpacts.set(strKey, impact);
    }
    for (const item of page.availability_overlay.items) {
      if (!mapAvailability.has(item.evidence_id)) mapAvailability.set(item.evidence_id, item);
    }
    strNextCursor = page.next_cursor;
    bHasNextPage = page.has_next_page;
  }

  return {
    queryId: first.query_id,
    projectId: first.project_id,
    direction: first.direction,
    root: first.root,
    purposes: [...first.purposes],
    asOfRegistrationSeq: first.as_of_registration_seq,
    observedAt: first.observed_at,
    nodes: [...mapNodes.values()],
    edges: [...mapEdges.values()],
    gaps: [...mapGaps.values()],
    impacts: [...mapImpacts.values()],
    coverage: first.coverage,
    counts: first.counts,
    truncated: first.truncated,
    truncationReasons: [...first.truncation_reasons],
    revision: bRevisionValid ? nRevision : null,
    reportSha256: first.report_sha256,
    availabilityItems: [...mapAvailability.values()],
    availabilityCheckedAt: first.availability_overlay.checked_at,
    nextCursor: strNextCursor,
    hasNextPage: bHasNextPage,
    loadedPages: nLoaded,
    ignoredPages: nIgnored,
  };
}

/** 已载入条数与报告计数分开陈述，避免把本页当总量。 */
export interface LoadedCounts {
  nodes: number;
  edges: number;
  gaps: number;
  impacts: number;
  text: string;
}

/**
 * 构造“已载入 / 报告计数”文案。
 *
 * @param merged 合并视图。
 * @returns 四个维度各自的已载入数量与合计文案。
 */
export function loadedCounts(merged: MergedQueryReport): LoadedCounts {
  const nNodes = merged.nodes.length;
  const nEdges = merged.edges.length;
  const nGaps = merged.gaps.length;
  const nImpacts = merged.impacts.length;
  return {
    nodes: nNodes,
    edges: nEdges,
    gaps: nGaps,
    impacts: nImpacts,
    text:
      `已载入 ${merged.loadedPages} 页：节点 ${nNodes}/${merged.counts.nodes}、` +
      `关系 ${nEdges}/${merged.counts.edges}、缺口 ${nGaps}/${merged.counts.gaps}、` +
      `影响 ${nImpacts}/${merged.counts.impacts}（分母为报告完整已枚举计数）`,
  };
}

// ---------------------------------------------------------------------------
// 覆盖与“声明交付 / 已确认使用 / 其余未知”
// ---------------------------------------------------------------------------

/** 训练成员口径的三段文案。 */
export interface UsageSummary {
  usage: LineageCoverage["usage"];
  knownTrainingMembers: number | null;
  confirmedTrainingMembers: number | null;
  unconfirmedTrainingMembers: number | null;
  declaredText: string;
  confirmedText: string;
  remainingText: string;
  summary: string;
  /** 服务端没有给出已确认口径：界面禁止把它显示成 0。 */
  confirmedUnknown: boolean;
}

/**
 * 生成“声明交付 N 条 / 已确认使用 M 条 / 其余未知”。
 *
 * - `confirmed_training_members=null` 或 usage=unknown 时确认口径保持未知；
 *   没有消费记录不是“0 条已使用”。
 * - usage=not_applicable 时整体标为不适用，不借用 0。
 *
 * @param coverage 报告覆盖信息。
 * @returns 分段文案与合并句。
 */
export function usageSummary(coverage: LineageCoverage): UsageSummary {
  const nKnown = coverage.known_training_members;
  const nConfirmed = coverage.confirmed_training_members;
  const nUnconfirmed = coverage.unconfirmed_training_members;
  if (coverage.usage === "not_applicable") {
    return {
      usage: coverage.usage,
      knownTrainingMembers: nKnown,
      confirmedTrainingMembers: nConfirmed,
      unconfirmedTrainingMembers: nUnconfirmed,
      declaredText: "训练成员统计不适用",
      confirmedText: "已确认使用：不适用",
      remainingText: "其余范围：不适用",
      summary: "训练成员统计不适用（该报告不以训练快照为终点，不能据此判断是否参与训练）",
      confirmedUnknown: nConfirmed === null,
    };
  }
  const declaredText = `声明交付 ${nKnown} 条`;
  const confirmedUnknown = nConfirmed === null;
  const confirmedText = confirmedUnknown
    ? "已确认使用：未知（未收到使用回传，不能按 0 计）"
    : `已确认使用 ${nConfirmed} 条`;
  let remainingText: string;
  if (confirmedUnknown) {
    remainingText = "其余未知（不能按 0 计）";
  } else if (nUnconfirmed !== null) {
    remainingText =
      nUnconfirmed === 0
        ? coverage.usage === "complete"
          ? "其余 0 条（全部已确认）"
          : "其余 0 条（报告口径；usage=partial，不能外推未回传部分）"
        : `其余 ${nUnconfirmed} 条未知`;
  } else {
    const nComputed = nKnown - nConfirmed;
    remainingText =
      nComputed >= 0
        ? `其余 ${nComputed} 条未知（按报告计数推算，服务端未单列）`
        : "其余未知（报告计数不自洽，不能按 0 计）";
  }
  return {
    usage: coverage.usage,
    knownTrainingMembers: nKnown,
    confirmedTrainingMembers: nConfirmed,
    unconfirmedTrainingMembers: nUnconfirmed,
    declaredText,
    confirmedText,
    remainingText,
    summary: `${declaredText} / ${confirmedText} / ${remainingText}`,
    confirmedUnknown,
  };
}

/** 覆盖范围的说明句（明确“平台已登记范围”，不声称外部全量）。 */
export function coverageNotice(coverage: LineageCoverage): string {
  const usageMap: Record<string, string> = {
    complete: "使用记录覆盖：完整",
    partial: "使用记录覆盖：部分",
    unknown: "使用记录覆盖：未知",
    not_applicable: "使用记录覆盖：不适用",
  };
  const backfillMap: Record<string, string> = {
    NOT_STARTED: "内部补登记：未开始",
    RUNNING: "内部补登记：进行中",
    COMPLETE: "内部补登记：完成",
    PARTIAL: "内部补登记：部分",
  };
  const reasons = coverage.reasons.length > 0 ? `；原因 ${coverage.reasons.join("、")}` : "";
  return (
    `覆盖范围：平台已登记证据（不声称机器人侧全量）；` +
    `${backfillMap[coverage.native_backfill_state] ?? `内部补登记：${coverage.native_backfill_state}`}；` +
    `${usageMap[coverage.usage] ?? `使用记录覆盖：${coverage.usage}`}${reasons}`
  );
}

// ---------------------------------------------------------------------------
// 状态标记与标签（文字标记，不只靠颜色）
// ---------------------------------------------------------------------------

/** 一个可渲染的文字标记。 */
export interface StatusMark {
  /** CSS 模块的语义键（known/pending/conflict/unknown/declared/confirmed/excluded/target/environment）。 */
  key: string;
  /** 必须存在的文字；颜色只是辅助。 */
  text: string;
}

/** 节点主体定义状态 → 文字标记（§17.6 优先级 CONFLICT > PENDING_REFERENCE > KNOWN）。 */
export function nodeStateMarker(state: string): StatusMark {
  switch (state) {
    case "KNOWN":
      return { key: "known", text: "已知" };
    case "PENDING_REFERENCE":
      return { key: "pending", text: "待补证（缺少主体定义）" };
    case "CONFLICT":
      return { key: "conflict", text: "冲突（声明互相矛盾）" };
    default:
      return { key: "unknown", text: `未识别状态（${state}）` };
  }
}

/** gap → 文字标记；待补证与冲突都不画成实线。 */
export function gapMarker(gap: LineageQueryGap): StatusMark {
  const strCode = gap.code.toUpperCase();
  if (strCode.includes("CONFLICT") || strCode.includes("DISPUT")) {
    return { key: "conflict", text: "冲突/争议（未计入关系）" };
  }
  if (
    strCode.includes("PENDING") ||
    strCode.includes("MISSING") ||
    strCode.includes("UNKNOWN") ||
    strCode.includes("REFERENCE") ||
    strCode.includes("GAP")
  ) {
    return { key: "pending", text: "待补证（未计入关系）" };
  }
  return { key: "unknown", text: "缺口（未计入关系）" };
}

/** 影响分类的中文标签。 */
export function classificationLabel(classification: string): string {
  const map: Record<string, string> = {
    CONFIRMED_EPISODE_USE: "已确认任务使用",
    CONFIRMED_LOAD: "已确认加载",
    CONFIRMED_TRAIN_USE: "已确认训练使用",
    DECLARED_SOURCE: "声明来源",
    ENVIRONMENT: "运行环境依赖",
    EVALUATION_ONLY: "仅评估/选择",
    EXCLUDED: "已排除",
    PLANNED_TARGET: "部署目标（未证运行）",
    RUN_USAGE_ONLY: "仅运行使用记录",
    SNAPSHOT_ONLY: "仅在快照（训练使用未确认）",
    SOURCE: "结构来源",
  };
  return map[classification] ?? `未识别分类（${classification}）`;
}

/** 影响分类 → 标记键（颜色/线型的辅助语义）。 */
export function classificationMarkKey(classification: string): string {
  const map: Record<string, string> = {
    CONFIRMED_EPISODE_USE: "confirmed",
    CONFIRMED_LOAD: "confirmed",
    CONFIRMED_TRAIN_USE: "confirmed",
    DECLARED_SOURCE: "declared",
    ENVIRONMENT: "environment",
    EVALUATION_ONLY: "evaluation",
    EXCLUDED: "excluded",
    PLANNED_TARGET: "target",
    RUN_USAGE_ONLY: "run-usage",
    SNAPSHOT_ONLY: "snapshot",
    SOURCE: "source",
  };
  return map[classification] ?? "unknown";
}

/** 训练依据标签：UNKNOWN 必须显示“未知”，不能显示“无”。 */
export function trainingBasisLabel(basis: string): string {
  const map: Record<string, string> = {
    UNKNOWN: "未知",
    DECLARED: "声明交付",
    RUN_USAGE_ONLY: "仅运行使用记录",
    CONFIRMED: "已确认",
    EVALUATION_ONLY: "仅评估",
    EXCLUDED: "已排除",
    NOT_APPLICABLE: "不适用",
  };
  return map[basis] ?? `未识别依据（${basis}）`;
}

/** 运行依据标签。 */
export function runtimeBasisLabel(basis: string): string {
  const map: Record<string, string> = {
    UNKNOWN: "未知",
    TARGET_ONLY: "仅部署目标",
    LOAD_REPORTED: "已报告加载",
    EPISODE_USE_REPORTED: "已报告任务使用",
    NOT_APPLICABLE: "不适用",
  };
  return map[basis] ?? `未识别依据（${basis}）`;
}

/** 输入角色标签（ADMISSION 与训练使用角色分开）。 */
export function inputRoleLabel(role: LineageInputRole | string): string {
  const map: Record<string, string> = {
    ADMISSION: "准入",
    OBSERVATION: "观测",
    ACTION_TARGET: "动作目标",
    INSTRUCTION: "指令",
    ANNOTATION_TARGET: "标注对象",
    UNKNOWN: "角色未知",
  };
  return map[role] ?? `未识别角色（${role}）`;
}

/** 关系类型标签（顺序同 relation_type 注册表）。 */
export function relationTypeLabel(type: LineageRelationType | string): string {
  const map: Record<string, string> = {
    stored_as: "存储为",
    converted_to: "转换为",
    derived_from: "派生自",
    materialized_in: "物化于",
    annotated_as: "标注为",
    checked_by: "质检为",
    reviewed_by: "审核为",
    snapshot_contains: "快照包含",
    snapshot_uses_evidence: "快照准入依据",
    declared_input_of_run: "声明为 run 输入",
    consumed_by_run: "run 使用",
    consumed_for_train: "训练使用",
    used_for_val: "验证使用",
    used_for_test: "测试使用",
    excluded_from_run: "排除于 run",
    produced_checkpoint: "产出检查点",
    evaluated_checkpoint: "评估检查点",
    proposed_as_candidate: "提名为候选",
    approved_as_candidate: "批准为候选",
    declared_release_source: "声明发布来源",
    adapted_to_release: "适配为发布",
    requires_runtime: "需要运行环境",
    targeted_by_deployment: "部署目标",
    operated_service: "服务运行",
    loaded_by_service: "服务加载",
    used_by_episode: "任务使用会话",
    initialized_from: "初始化自",
    resumed_from: "恢复自",
  };
  return map[type] ?? `未识别关系（${type}）`;
}

/**
 * 影响行的“声明交付 / 已确认使用”语义。
 *
 * @param impact 影响行。
 * @returns 标记与说明；两者都没有时明确写“无使用记录（未知）”。
 */
export function usageEvidence(impact: LineageQueryPage["impacts"][number]): StatusMark {
  const bConfirmed =
    impact.classification.startsWith("CONFIRMED_") ||
    impact.training_basis === "CONFIRMED" ||
    impact.runtime_basis === "LOAD_REPORTED" ||
    impact.runtime_basis === "EPISODE_USE_REPORTED";
  const bDeclared =
    impact.classification === "DECLARED_SOURCE" || impact.training_basis === "DECLARED";
  if (bConfirmed && bDeclared) {
    return { key: "confirmed", text: "声明来源 + 已确认使用记录" };
  }
  if (bConfirmed) return { key: "confirmed", text: "已确认使用/加载记录" };
  if (bDeclared) return { key: "declared", text: "仅声明交付（未确认实际使用）" };
  return { key: "unknown", text: "无使用记录（未知，不代表未使用）" };
}

/** 截断说明：截断与资料缺口分开陈述（§6.4）。 */
export interface TruncationNotice {
  truncated: boolean;
  text: string;
  reasons: string[];
}

/**
 * 构造遍历截断说明。
 *
 * @param report 只要求 truncated/truncation_reasons。
 * @returns 说明；未截断也强调覆盖范围仅限已登记证据。
 */
export function truncationNotice(report: {
  truncated: boolean;
  truncation_reasons: string[];
}): TruncationNotice {
  const reasons = [...report.truncation_reasons];
  if (!report.truncated) {
    return {
      truncated: false,
      text: "未在遍历边界截断；覆盖范围仍仅限平台已登记证据，不代表外部全量。",
      reasons,
    };
  }
  return {
    truncated: true,
    text:
      `已截断（${reasons.length > 0 ? reasons.join("、") : "服务端未给出原因"}）：` +
      "未遍历部分不能视为“没有影响”；可用同一水位另发查询逐层展开，新报告单独计数。",
    reasons,
  };
}

// ---------------------------------------------------------------------------
// 时间与未知值
// ---------------------------------------------------------------------------

/**
 * 显示时间；解析失败时保留原始字符串，绝不显示 Invalid Date。
 *
 * @param value 服务端时间字符串；null/undefined 显示“未知”。
 * @returns 可显示文本。
 */
export function formatTimestamp(value: string | null | undefined): string {
  if (value === null || value === undefined || value === "") return "未知";
  const date = new Date(value);
  if (Number.isNaN(date.getTime())) return value;
  return date.toLocaleString("zh-CN", { hour12: false });
}

/** 未知值统一显示“未知”；0 保持 0。 */
export function unknownText(value: string | number | null | undefined): string {
  if (value === null || value === undefined || value === "") return "未知";
  return String(value);
}

/**
 * 缩短长标识符用于表格；完整值放在 title/详情里。
 *
 * @param strValue 标识符。
 * @param nKeep 保留前缀长度。
 * @returns 截断文本；空值显示“—”。
 */
export function shortHex(strValue: string | null | undefined, nKeep = 12): string {
  if (!strValue) return "—";
  return strValue.length > nKeep ? `${strValue.slice(0, nKeep)}…` : strValue;
}

/** 实体引用的单行展示（不把昵称当身份）。 */
export function entityRefLabel(ref: LineageEntityRef | null | undefined): string {
  if (ref === null || ref === undefined) return "（实体未知）";
  const anyRef = ref as unknown as Record<string, unknown>;
  switch (anyRef.kind) {
    case "package":
      return `package ${shortHex(String(anyRef.id))} v${String(anyRef.version)}`;
    case "derived_episode":
      return `derived_episode ${shortHex(String(anyRef.id))} v${String(anyRef.version)} #${String(
        anyRef.episode_index,
      )}`;
    case "annotation":
    case "qc":
      return `${String(anyRef.kind)} ${shortHex(String(anyRef.id))} v${String(anyRef.version)} #${String(
        anyRef.episode_index,
      )}`;
    case "checkpoint":
      return `checkpoint ${String(anyRef.run_id)}/${String(anyRef.attempt_id)} @step ${String(
        anyRef.step,
      )}`;
    default:
      return `${String(anyRef.kind ?? "unknown")} ${String(anyRef.id ?? "（缺少 ID）")}`;
  }
}

/** 用途标签。 */
export function purposeLabel(purpose: string): string {
  const map: Record<string, string> = {
    source: "原始来源",
    snapshot: "快照",
    declared: "声明交付",
    train: "训练",
    val: "验证",
    test: "测试",
    deployment: "部署",
    runtime: "运行",
  };
  return map[purpose] ?? `未识别用途（${purpose}）`;
}

/** 方向标签与语义说明。 */
export function directionLabel(direction: LineageDirection): string {
  return direction === "TRACE" ? "反向来源追溯" : "正向影响查询";
}

/** 方向语义说明（避免把影响当因果）。 */
export function directionNotice(direction: LineageDirection): string {
  return direction === "TRACE"
    ? "从根实体反向查来源：只展示已登记证据能支持的关系；缺记录的位置留在缺口里。"
    : "从根实体正向查影响：分类表示当前已知的用途/使用状态，不代表因果、梯度贡献或线上故障归因。";
}

// ---------------------------------------------------------------------------
// 导入任务
// ---------------------------------------------------------------------------

/** 任务状态中文标签。 */
export function taskStateLabel(state: LineageTaskState | string): string {
  const map: Record<string, string> = {
    QUEUED: "排队中",
    RUNNING: "运行中",
    SUCCEEDED: "成功",
    PARTIAL: "部分成功",
    FAILED: "失败",
    CANCELED: "已取消",
  };
  return map[state] ?? `未识别状态（${state}）`;
}

/**
 * 是否继续 3 秒轮询：只有 QUEUED/RUNNING 需要；终态立即停止（§15.2）。
 *
 * @param state 任务状态。
 * @returns true 表示还需要轮询。
 */
export function shouldPollTask(state: LineageTaskState | string): boolean {
  return state === "QUEUED" || state === "RUNNING";
}

/** 任务动作可用性（取消 / 基础设施重试）。 */
export interface TaskActions {
  canCancel: boolean;
  cancelReason: string | null;
  canRetry: boolean;
  retryReason: string | null;
}

/**
 * 计算任务动作可用性。
 *
 * - 取消：仅 QUEUED/RUNNING 且尚未请求取消；能力关闭时仍允许取消（§11.1）。
 * - 重试：仅 FAILED、last_error_code 属于暂时错误（§12.2）且未达到 max_attempts；
 *   能力关闭时不允许发起新处理（重试属于新处理）。
 *
 * @param task 任务。
 * @param opts.processingAllowed 能力是否允许新处理（默认 true）。
 * @returns 两个动作的可用性与禁用原因。
 */
export function taskActions(
  task: LineageImportTask,
  opts: { processingAllowed?: boolean } = {},
): TaskActions {
  const bProcessingAllowed = opts.processingAllowed ?? true;
  const bActive = task.state === "QUEUED" || task.state === "RUNNING";
  let cancelReason: string | null = null;
  if (!bActive) cancelReason = "任务已结束，无需取消。";
  else if (task.cancel_requested) cancelReason = "已请求取消，等待服务端收束；逐项已提交事实保留。";
  let retryReason: string | null = null;
  if (!bProcessingAllowed) retryReason = "血缘能力已关闭：不能发起新的处理动作。";
  else if (task.state !== "FAILED") retryReason = "只有 FAILED 任务可以重试；invalid/conflict 项不会被重试。";
  else if (task.attempt >= task.max_attempts) {
    retryReason = `已达最大尝试次数（${task.attempt}/${task.max_attempts}）。`;
  } else if (!isLineageRetryableErrorCode(task.last_error_code)) {
    // §12.2：只有"暂时错误"（源/存储不可用）才允许显式 retry；材料问题重跑不会变好。
    retryReason =
      task.last_error_code === null
        ? "任务失败未给出暂时错误码：只允许重新导入修复后的材料，不重试本次失败。"
        : `最近错误 ${task.last_error_code} 不是暂时错误：重跑不会改变结果，请修复材料或新建 transfer。`;
  }
  return {
    canCancel: cancelReason === null,
    cancelReason,
    canRetry: retryReason === null,
    retryReason,
  };
}

/**
 * 一次"用户新操作"的幂等键。
 *
 * 用于维护类动作（backfill/rebuild）与报告清理：这类动作的请求体几乎恒定，若沿用
 * 「路由 + 请求体」派生的稳定键，第二次人工发起会被服务端当成同一意图重放旧任务，
 * 人以为重跑了实际什么都没发生。
 *
 * 约定（调用方负责）：
 * - 用户点一次 → `beginLineageAction` 生成新键；
 * - 网络失败/响应丢失（status 0、5xx、429）→ 复用同一个键重试同一操作；
 * - 用户改了目标或明确再发起一次 → 再 `beginLineageAction`。
 *
 * @param strLabel 用途前缀（backfill/rebuild/purge）。
 * @returns 1–128 个可打印 ASCII 的键。
 */
export function beginLineageAction(strLabel: string): string {
  return freshLineageKey(strLabel);
}

/** 判断失败是否应当"复用旧键重试同一操作"（而不是换新键）。 */
export function shouldReuseActionKeyOnError(e: unknown): boolean {
  if (!(e instanceof SpApiError)) return true; // 网络/超时（status 0）
  return e.status === 0 || e.status === 429 || e.status === 502 || e.status === 503 || e.status === 504;
}

/** 报告清理请求体构造结果。 */
export type PurgeActionResult =
  | { ok: true; body: { expected_revision: number; reason: string } }
  | { ok: false; errors: LineageFieldError[] };

/**
 * 构造报告清理（purge）请求体。
 *
 * §11.1/§13.3：清理必须带 expected_revision（来自当前读到的报告）与理由；服务端只释放
 * 该报告自己的 Blob 引用并留轻量墓碑，之后 GET/导出返回 410。
 *
 * @param params.expectedRevision 当前报告/墓碑的 revision（正整数）。
 * @param params.reason 人工清理理由（非空，≤512 UTF-8 字节）。
 * @returns 校验结果；失败时不发请求。
 */
export function buildPurgeAction(params: {
  expectedRevision: number;
  reason: string;
}): PurgeActionResult {
  const errors: LineageFieldError[] = [];
  if (!Number.isSafeInteger(params.expectedRevision) || params.expectedRevision < 1) {
    errors.push({ field: "expectedRevision", message: "expected_revision 必须是正整数（取当前报告 revision）" });
  }
  const strReason = params.reason.trim();
  if (strReason === "") {
    errors.push({ field: "reason", message: "请填写清理理由（人工清理必须可追溯）" });
  } else if (utf8ByteLength(strReason) > 512) {
    errors.push({ field: "reason", message: "理由超过 512 UTF-8 字节，请缩短" });
  }
  if (errors.length > 0) return { ok: false, errors };
  return { ok: true, body: { expected_revision: params.expectedRevision, reason: strReason } };
}

/**
 * 两次清理请求体是否"同一意图"（决定是否复用上次网络失败保留的幂等键）。
 *
 * 只有逐字段相同才算同一意图：`reason` 被人工改过、或 revision 因重读而变化，都是
 * **新**意图，必须换新键；否则服务端按旧指纹重放旧的清理意图，人以为改了理由实际
 * 没有生效。这里不做 trim / 不忽略字段——服务端指纹也是逐字段的。
 *
 * @param a 已发出的请求体（随键一起保存）。
 * @param b 本次待发请求体。
 * @returns 完全相同时 true。
 */
export function purgeActionBodyEquals(
  a: { expected_revision: number; reason: string },
  b: { expected_revision: number; reason: string },
): boolean {
  return a.expected_revision === b.expected_revision && a.reason === b.reason;
}

/** 任务进度文案；processed/total 原样来自服务端。 */
export function importProgressText(task: LineageImportTask): string {
  const strBase = `${task.processed}/${task.total} 项已处理（第 ${task.attempt}/${task.max_attempts} 次尝试）`;
  const strCancel = task.cancel_requested ? "；已请求取消" : "";
  const strError = task.last_error_code ? `；最近错误 ${task.last_error_code}` : "";
  return `${strBase}${strCancel}${strError}`;
}

/** 逐项状态中文标签。 */
export function itemStatusLabel(status: LineageItemStatus | string): string {
  const map: Record<string, string> = {
    accepted: "已接收",
    already_received: "此前已接收",
    pending_reference: "待补引用",
    invalid: "无效",
    conflict: "冲突",
    unsupported: "不支持",
    canceled: "已取消",
  };
  return map[status] ?? `未识别状态（${status}）`;
}

/** 逐项原因码中文标签；null 表示无问题。 */
export function itemReasonLabel(reason: LineageItemReason | string | null): string {
  if (reason === null || reason === "") return "无";
  const map: Record<string, string> = {
    FILE_MISSING: "文件缺失",
    HASH_MISMATCH: "摘要不符",
    INVALID_PAYLOAD: "载荷不合法",
    UNSUPPORTED_PARSER: "无对应解析器",
    FORBIDDEN_RECORD_TYPE: "禁止的记录类型",
    REFERENCE_MISSING: "引用缺失",
    IMMUTABLE_CONFLICT: "不可变内容冲突",
    PARALLEL_CORRECTION: "并行更正冲突",
    INVALID_CORRECTION: "更正不合法",
    NATIVE_SOURCE_DELETED: "平台源已删除",
    TASK_CANCELED: "任务取消",
  };
  return map[reason] ?? `未识别原因（${reason}）`;
}

/** 逐项“首次 vs 当前”对比。 */
export interface ItemStatusDiff {
  changed: boolean;
  text: string;
  initialText: string;
  currentText: string;
}

/**
 * 对比首次接收状态与当前状态（§11.2：两者分开，引用补齐不回写首轮结论）。
 *
 * @param item 逐项记录。
 * @returns 对比结果；原因码附在当前状态后。
 */
export function itemStatusDiff(item: LineageImportItem): ItemStatusDiff {
  const initialText = itemStatusLabel(item.initial_status);
  const currentText = itemStatusLabel(item.status);
  const reasonText = item.reason_code ? `（${itemReasonLabel(item.reason_code)}）` : "";
  const changed = item.initial_status !== item.status;
  return {
    changed,
    initialText,
    currentText,
    text: changed
      ? `首次 ${initialText} → 当前 ${currentText}${reasonText}`
      : `首次与当前一致：${currentText}${reasonText}`,
  };
}

/** 首次/当前计数的差异说明（成功数与待补引用分开）。 */
export function importCountsText(task: LineageImportTask): string {
  const initial = task.initial_counts;
  const current = task.current_counts;
  const keys: LineageItemStatus[] = [
    "accepted",
    "already_received",
    "pending_reference",
    "invalid",
    "conflict",
    "unsupported",
    "canceled",
  ];
  return keys
    .map((key) => {
      const a = initial[key];
      const b = current[key];
      if (a === undefined || b === undefined) return `${key} 未知（字段缺失）`;
      return a === b ? `${key} ${b}` : `${key} ${a}→${b}`;
    })
    .join("；");
}

/**
 * 合并逐项列表（按 index_ordinal 去重，后读覆盖）。
 *
 * 逐项按 index_ordinal 升序；引用补齐后 current status 变化、initial status 不回写。
 *
 * @param vCurrent 当前逐项。
 * @param vIncoming 新读到的逐项。
 * @returns 按 index_ordinal 升序的新数组。
 */
export function mergeImportItems(
  vCurrent: LineageImportItem[],
  vIncoming: LineageImportItem[],
): LineageImportItem[] {
  const mapItems = new Map<number, LineageImportItem>();
  for (const item of vCurrent) mapItems.set(item.index_ordinal, item);
  for (const item of vIncoming) mapItems.set(item.index_ordinal, item);
  return [...mapItems.values()].sort((a, b) => a.index_ordinal - b.index_ordinal);
}

// ---------------------------------------------------------------------------
// 证据
// ---------------------------------------------------------------------------

/** 文件完整性标签。 */
export function integrityLabel(integrity: string): StatusMark {
  const map: Record<string, StatusMark> = {
    passed: { key: "known", text: "校验通过" },
    failed: { key: "conflict", text: "校验失败" },
    unavailable: { key: "unknown", text: "校验结果不可用（不是通过）" },
  };
  return map[integrity] ?? { key: "unknown", text: `未识别校验状态（${integrity}）` };
}

/** 关联一致性标签。 */
export function consistencyLabel(consistency: string): StatusMark {
  const map: Record<string, StatusMark> = {
    consistent: { key: "known", text: "关联一致" },
    pending_reference: { key: "pending", text: "待补引用（当前结论未定）" },
    conflict: { key: "conflict", text: "存在冲突（不进入有效关系）" },
    invalid: { key: "unknown", text: "关联无效" },
  };
  return map[consistency] ?? { key: "unknown", text: `未识别一致性（${consistency}）` };
}

/** 源文件可读性标签（overlay 之外，不改变已登记事实）。 */
export function availabilityLabel(state: string): StatusMark {
  const map: Record<string, StatusMark> = {
    available: { key: "known", text: "当前文件可读" },
    deleted: { key: "unknown", text: "当前文件已删除（历史摘要仍保留）" },
    missing: { key: "pending", text: "当前文件缺失" },
    unreadable: { key: "pending", text: "当前文件暂不可读（不是已删除）" },
  };
  return map[state] ?? { key: "unknown", text: `未识别可读性（${state}）` };
}

/** 证据历史事件标签。 */
export function evidenceEventLabel(event: string): string {
  const map: Record<string, string> = {
    RECEIVED: "接收",
    RECONCILED: "关联复核",
    SUPERSEDED: "被取代",
    CONFLICT: "进入冲突",
    RESOLVED: "人工处理",
  };
  return map[event] ?? `未识别事件（${event}）`;
}

// ---------------------------------------------------------------------------
// 矛盾处理
// ---------------------------------------------------------------------------

/** 矛盾状态标签。 */
export function conflictStateLabel(state: string): string {
  return state === "OPEN" ? "待处理" : state === "RESOLVED" ? "已有处理决定" : `未识别状态（${state}）`;
}

/** 决定标签。 */
export function decisionLabel(decision: string): string {
  const map: Record<string, string> = {
    SELECT_DECLARATION: "采用某一声明",
    REJECT_ALL: "拒绝本组全部声明",
  };
  return map[decision] ?? `未识别决定（${decision}）`;
}

/** 矛盾原因标签。 */
export function conflictReasonLabel(reason: string): string {
  const map: Record<string, string> = {
    IMMUTABLE_CONFLICT: "不可变内容冲突",
    PARALLEL_CORRECTION: "并行更正冲突",
  };
  return map[reason] ?? `未识别原因（${reason}）`;
}

/** 处理按钮可用性：只有 data.manage 才出现（§15.2）。 */
export interface ConflictActionState {
  allowed: boolean;
  reason: string | null;
}

/**
 * 判定矛盾处理入口是否可用。
 *
 * @param conflict 矛盾组。
 * @param bHasManage 当前账号是否有 data.manage。
 * @returns 可用性与禁用原因。
 */
export function canResolveConflict(
  conflict: LineageConflictRecord,
  bHasManage: boolean,
): ConflictActionState {
  if (!bHasManage) {
    return { allowed: false, reason: "处理矛盾需要「数据管理」（data.manage）权限。" };
  }
  if (conflict.state !== "OPEN" && conflict.state !== "RESOLVED") {
    return { allowed: false, reason: `未识别的矛盾状态（${conflict.state}）` };
  }
  return { allowed: true, reason: null };
}

/** conflict_resolution 构造结果。 */
export type ConflictResolutionResult =
  | { ok: true; body: LineageConflictResolution }
  | { ok: false; errors: LineageFieldError[] };

/** UTF-8 字节长度（reason 上限 512 字节，不是字符数）。 */
export function utf8ByteLength(strText: string): number {
  if (typeof TextEncoder !== "undefined") return new TextEncoder().encode(strText).length;
  // 兜底：按 UTF-8 编码规则手工计数，避免依赖运行时实现。
  let nBytes = 0;
  for (const ch of strText) {
    const nCode = ch.codePointAt(0) ?? 0;
    if (nCode <= 0x7f) nBytes += 1;
    else if (nCode <= 0x7ff) nBytes += 2;
    else if (nCode <= 0xffff) nBytes += 3;
    else nBytes += 4;
  }
  return nBytes;
}

/**
 * 构造矛盾处理请求体。
 *
 * - SELECT_DECLARATION 必须给被选中声明的 record_sha256；
 *   REJECT_ALL 必须为 null（拒绝时不选任何声明）。
 * - reason 必填且 ≤512 UTF-8 字节；revision 来自当前读取（CAS），不自动覆盖。
 *
 * @param input 表单输入。
 * @returns 请求体或逐字段错误。
 */
export function buildConflictResolution(input: {
  expectedRevision: string | number;
  decision: string;
  selectedRecordSha256?: string | null;
  reason: string;
}): ConflictResolutionResult {
  const errors: LineageFieldError[] = [];
  const nRevision =
    typeof input.expectedRevision === "number"
      ? input.expectedRevision
      : Number(String(input.expectedRevision).trim());
  if (!Number.isSafeInteger(nRevision) || nRevision < 1) {
    errors.push({ field: "expectedRevision", message: "revision 必须是正整数" });
  }
  const strDecision = input.decision;
  if (strDecision !== "SELECT_DECLARATION" && strDecision !== "REJECT_ALL") {
    errors.push({ field: "decision", message: "决定只能是 SELECT_DECLARATION 或 REJECT_ALL" });
  }
  const strSelected = (input.selectedRecordSha256 ?? "").trim();
  if (strDecision === "SELECT_DECLARATION") {
    if (!/^[0-9a-f]{64}$/.test(strSelected)) {
      errors.push({ field: "selectedRecordSha256", message: "选择声明时必须给出 64 位 sha256" });
    }
  } else if (strDecision === "REJECT_ALL" && strSelected) {
    errors.push({ field: "selectedRecordSha256", message: "REJECT_ALL 不选择任何声明，摘要必须为空" });
  }
  const strReason = input.reason.trim();
  if (!strReason) errors.push({ field: "reason", message: "理由必填" });
  else if (utf8ByteLength(strReason) > 512) {
    errors.push({ field: "reason", message: "理由不能超过 512 UTF-8 字节" });
  }
  if (errors.length > 0) return { ok: false, errors };
  return {
    ok: true,
    body: {
      expected_revision: nRevision,
      decision: strDecision as "SELECT_DECLARATION" | "REJECT_ALL",
      selected_record_sha256: strDecision === "SELECT_DECLARATION" ? strSelected : null,
      reason: strReason,
    },
  };
}

// ---------------------------------------------------------------------------
// 请求代际（切换项目 / root / 报告时丢弃旧响应）
// ---------------------------------------------------------------------------

/** 单调请求代际：只有最新令牌的响应可以写入界面。 */
export interface RequestGeneration {
  /** 开启新代际并返回令牌。 */
  begin(): number;
  /** 令牌是否仍是当前代际。 */
  isCurrent(token: number): boolean;
  /** 当前代际值。 */
  current(): number;
}

/**
 * 创建请求代际计数器。
 *
 * 用法：切换项目/root/报告或重新加载时 `const token = gen.begin()`；
 * 响应回来后先判 `gen.isCurrent(token)`，否则丢弃（不写 state、不报错覆盖）。
 *
 * @returns 独立计数器。
 */
export function createRequestGeneration(): RequestGeneration {
  let nCurrent = 0;
  return {
    begin: () => {
      nCurrent += 1;
      return nCurrent;
    },
    isCurrent: (token: number) => token === nCurrent,
    current: () => nCurrent,
  };
}

// ---------------------------------------------------------------------------
// 轮询：单飞 + 代际丢弃（导入列表 / 导入详情 / 运维任务共用同一实现）
// ---------------------------------------------------------------------------

/** `createPollLoop` 的选项。 */
export interface PollLoopOptions<T> {
  /** 轮询间隔（毫秒）；测试可传 0 自行驱动。 */
  intervalMs: number;
  /** 本代际是否仍然有效；返回 false 时结果不落地（切任务/卸载后由调用方反转）。 */
  isCurrent: () => boolean;
  /** 一次 tick 的读取：返回本次结果，失败应自身吞掉或由 onChange 之外的路径处理。 */
  read: () => Promise<T>;
  /** 读取成功且代际仍有效时落地。 */
  onChange: (value: T) => void;
  /** tick 出错时不打断后续 tick；错误交调用方记录，不写界面。 */
  onError?: (e: unknown) => void;
}

/** 单飞轮询句柄。 */
export interface PollLoop<T> {
  /** 立即执行一次 tick（已与在途 tick 冲突时返回 null，不发新请求）。 */
  tick(): Promise<T | null>;
  /** 停止：作废后续落地并清计时器（幂等）。 */
  stop(): void;
  /** 是否有一轮在途（测试与诊断用）。 */
  isInFlight(): boolean;
}

/**
 * 创建"同一时刻只允许一轮在途"的轮询循环。
 *
 * 这是导入列表、导入详情与运维任务三条轮询路径的**唯一**实现：调用方只给
 * `read`/`onChange`/`isCurrent`，单飞与代际判定都在这里，避免各页面各写一份
 * 布尔量而实际没有共享行为。
 *
 * - 单飞：`tick()` 在上一轮未结束时返回 `null`，不叠加请求、不排队。
 * - 代际：结果落地前再判一次 `isCurrent()`，切任务/卸载后的迟到响应被丢弃。
 * - 失败：交给 `onError` 且**不**改写界面，下一 tick 自然重试（终态以服务端为准）。
 *
 * @param opts 读取/落地/代际与间隔。
 * @returns 句柄；调用方负责在清理时 `stop()`。
 */
export function createPollLoop<T>(opts: PollLoopOptions<T>): PollLoop<T> {
  let bStopped = false;
  let bInFlight = false;
  const tick = async (): Promise<T | null> => {
    if (bStopped || bInFlight) return null;
    if (!opts.isCurrent()) return null;
    bInFlight = true;
    let value: T;
    try {
      value = await opts.read();
    } catch (e) {
      bInFlight = false;
      if (bStopped || !opts.isCurrent()) return null;
      opts.onError?.(e);
      return null;
    }
    bInFlight = false;
    // 在途期间被 stop 或换了代际：结果丢弃，不写 state。
    if (bStopped || !opts.isCurrent()) return null;
    opts.onChange(value);
    return value;
  };
  const ivl = opts.intervalMs > 0 ? setInterval(() => void tick(), opts.intervalMs) : null;
  return {
    tick,
    stop: () => {
      bStopped = true;
      if (ivl !== null) clearInterval(ivl);
    },
    isInFlight: () => bInFlight,
  };
}

// ---------------------------------------------------------------------------
// 查询结果行的证据链接（页面用，不依赖路由实现）
// ---------------------------------------------------------------------------

/** 证据页路由（hash 路由）。 */
export function evidenceHref(strEvidenceId: string): string {
  return `#/lineage/evidence/${strEvidenceId}`;
}

/** 导出的下载文件名（§17.6：lineage-{32hex}-{水位}.{json|csv}）。 */
export function queryExportFilename(
  strQueryId: string,
  nAsOfRegistrationSeq: number,
  strFormat: LineageExportFormat,
): string {
  return exportFilenameFromApi(strQueryId, nAsOfRegistrationSeq, strFormat);
}

/**
 * 导出链接（只用于"复制链接/诊断"，不要放进 `<a download>`）。
 *
 * 页面真正的下载走 `LineageClient.exportQuery`：裸链接带不上项目头，也无法把
 * 401/403/410 翻译成可读原因。
 */
export function queryExportLinks(
  strEndpoint: string,
  strQueryId: string,
  nAsOfRegistrationSeq: number,
): { json: { url: string; filename: string }; csv: { url: string; filename: string } } {
  return {
    json: {
      url: queryExportUrl(strEndpoint, strQueryId, "json"),
      filename: exportFilenameFromApi(strQueryId, nAsOfRegistrationSeq, "json"),
    },
    csv: {
      url: queryExportUrl(strEndpoint, strQueryId, "csv"),
      filename: exportFilenameFromApi(strQueryId, nAsOfRegistrationSeq, "csv"),
    },
  };
}

/**
 * 影响行的路径文本：节点 ID 序列，用于表格与详情。
 *
 * @param path 关系 ID 序列（服务端给出的最短路径边）。
 * @returns 以 ` → ` 连接；空路径表示根自身或未给出。
 */
export function pathText(path: string[]): string {
  return path.length === 0 ? "（根实体，无路径边）" : path.join(" → ");
}

/**
 * 报告事实的只读摘要（给“另查最新”入口用）。
 *
 * 旧报告不因新证据改写；管理员处理后也只能生成新水位的新报告。
 *
 * @param report 合并视图或报告元数据。
 * @returns 供界面展示的一行说明。
 */
export function reportIdentityText(report: {
  queryId: string;
  asOfRegistrationSeq: number;
  observedAt: string;
  reportSha256: string;
}): string {
  return (
    `query ${report.queryId} · 水位 ${report.asOfRegistrationSeq} · 生成 ${formatTimestamp(
      report.observedAt,
    )} · 报告摘要 ${shortHex(report.reportSha256, 16)}`
  );
}
