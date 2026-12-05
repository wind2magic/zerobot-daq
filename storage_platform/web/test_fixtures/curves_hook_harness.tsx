import { StrictMode, useEffect, useState } from "react";
import { createRoot } from "react-dom/client";
import { useReviewCurves } from "../src/review/curves/useReviewCurves.ts";

/**
 * 审核曲线读取 hook 的真实渲染夹具（仅测试用，不进产物）。
 *
 * 用真实 React 18（`react-dom/client`）挂载真实 hook，观察三件事：
 * 1. `schema=2` 但缺 `qc_ref` / 固定版本时**不得无限重渲染**（旧实现把每次渲染新建的
 *    状态对象放进 effect 依赖，`setState` 会自激，整页卡死）；
 * 2. 身份切换后不得把上一份已加载曲线画出来（同一次提交内就要遮蔽）；
 * 3. 拦截 ↔ 解除拦截来回切换都能收敛。
 *
 * 结果写进 `window.__probe`，由 `smoke_curves_hook_render.mjs` 用 Playwright 读取。
 */

/**
 * 摘要：**必须与生产同一算法**（SHA-256）。
 *
 * 夹具若换成玩具哈希，校验会以"摘要不一致"失败，测到的就不是被观察的行为；
 * 这里直接用 hash-wasm（生产默认实现，已在依赖里）。
 */
async function digestOf(bytes: ArrayBuffer): Promise<string> {
  const { createSHA256 } = await import("hash-wasm");
  const hasher = await createSHA256();
  hasher.init();
  hasher.update(new Uint8Array(bytes));
  return hasher.digest("hex");
}

function toBytes(jsValue: unknown): ArrayBuffer {
  return new TextEncoder().encode(JSON.stringify(jsValue)).buffer as ArrayBuffer;
}

const kSidecar = {
  schema_version: 1,
  episode_index: 0,
  timebase: { unit: "us", clock_domain: "monotonic", timestamp_kind: "frame_start",
              reference_stream: "arm/left" },
  t_us: [0, 100],
  gaps_us: [],
  series: [{ stream: "arm/left", kind: "recorded", dims: ["j1"], values: [[1], [2]] }],
};

const kSidecarBytes = toBytes(kSidecar);

/**
 * 夹具的完整构造（异步：摘要要用真实 SHA-256）。
 *
 * 报告里的 `curves_ref` 与清单条目的 sha/size 全部由**同一份字节**算出，
 * 否则"已加载"永远走不到，测到的只是校验失败路径。
 */
async function buildFixture() {
  const sidecarSha = await digestOf(kSidecarBytes);
  const report = {
    schema_version: 2,
    mode: "annotated_multimodal_v1",
    identity: { package_id: "src-pkg", episode_index: 0, generation: 1 },
    coverage: [{ stream: "time_axis", rule: "MM-T02", sample_count: 2, gaps_us: [] }],
    curves_ref: {
      path: "qc/episodes/000000.curves.json",
      sha256: sidecarSha,
      size: kSidecarBytes.byteLength,
      schema_version: 1,
    },
  };
  const reportBytes = toBytes(report);
  const reportSha = await digestOf(reportBytes);
  const api = {
    nCalls: 0,
    async getVersion() {
      this.nCalls += 1;
      return { manifest: { entries: [
        { path: "qc/episodes/000000.json", role: "auxiliary", blob_id: "blob-report",
          size: reportBytes.byteLength, sha256: reportSha },
        { path: "qc/episodes/000000.curves.json", role: "auxiliary", blob_id: "blob-curves",
          size: kSidecarBytes.byteLength, sha256: sidecarSha },
      ] } };
    },
    async getBlobBytes(strBlob: string) {
      this.nCalls += 1;
      if (strBlob === "blob-report") return reportBytes;
      if (strBlob === "blob-curves") return kSidecarBytes;
      return new ArrayBuffer(0);
    },
  };
  return { api, reportSha };
}

/** Playwright 读取的观测面：每个场景单独计数，避免场景间串味。 */
const probe = {
  /** 场景名 → 该场景内的渲染次数。 */
  renders: {} as Record<string, number>,
  /** 场景名 → 出现过的状态种类（按出现顺序去重）。 */
  kinds: {} as Record<string, string[]>,
  /** 未捕获错误（含 React 的无限更新报错）。 */
  errors: [] as string[],
  /** 当前场景名，由 hash 决定。 */
  scenario: "",
};
(window as unknown as { __probe: typeof probe }).__probe = probe;

function scenarioFromHash(): string {
  return window.location.hash.replace(/^#\/?/, "") || "blocked-missing-ref";
}

/** 三种流转：完整 / 缺报告摘要 / 缺固定版本。 */
function flowOf(strPhase: string, strReportSha: string) {
  if (strPhase === "no-ref") {
    return { bSchema2: true, jsQcRef: { package_id: "qc-pkg", version: 1 }, nGeneration: 1,
             strQcPackageId: "qc-pkg", nQcVersion: 1 };
  }
  if (strPhase === "no-version") {
    return { bSchema2: true, jsQcRef: null, nGeneration: null, strQcPackageId: "", nQcVersion: 0 };
  }
  return { bSchema2: true, jsQcRef: { package_id: "qc-pkg", version: 1,
                                      report_sha256: strReportSha },
           nGeneration: 1, strQcPackageId: "qc-pkg", nQcVersion: 1 };
}

/** 挂载真实 hook 的最小宿主。 */
type Fixture = Awaited<ReturnType<typeof buildFixture>>;

function HookHost({ strInitialPhase, jsFixture }: { strInitialPhase: string; jsFixture: Fixture }) {
  const [strPhase, setPhase] = useState(strInitialPhase);
  const jsState = useReviewCurves(
    jsFixture.api as never, "scope",
    { strPackageId: "src-pkg", nVersion: 1, nEpisode: 0 },
    flowOf(strPhase, jsFixture.reportSha) as never,
    [0, 100],
  );
  const strScenario = probe.scenario;
  probe.renders[strScenario] = (probe.renders[strScenario] ?? 0) + 1;
  const vKinds = (probe.kinds[strScenario] ??= []);
  if (vKinds[vKinds.length - 1] !== jsState.kind) vKinds.push(jsState.kind);
  // Playwright 通过它切换流转（loaded ↔ 缺摘要 ↔ 缺版本）。
  (window as unknown as { __setPhase: (s: string) => void }).__setPhase = setPhase;
  return <output data-testid="curves-kind" data-phase={strPhase}
                 data-reason={(jsState as { strReason?: string }).strReason ?? ""}>{jsState.kind}</output>;
}

/** 场景 → 首次渲染的流转阶段（显式表，避免三元串联写错分支）。 */
const kInitialPhase: Record<string, string> = {
  "blocked-missing-ref": "no-ref",
  "blocked-missing-version": "no-version",
  "loaded-then-blocked": "loaded",
  "blocked-then-loaded": "no-ref",
};

function App({ jsFixture }: { jsFixture: Fixture }) {
  const [strScenario, setScenario] = useState(scenarioFromHash);
  probe.scenario = strScenario;
  useEffect(() => {
    const fnHash = () => setScenario(scenarioFromHash());
    window.addEventListener("hashchange", fnHash);
    return () => window.removeEventListener("hashchange", fnHash);
  }, []);
  // key 让每个场景拿到全新的宿主与状态，场景之间互不影响。
  return <section data-testid="scenario" data-scenario={strScenario}>
    <HookHost key={strScenario} strInitialPhase={kInitialPhase[strScenario] ?? "loaded"}
              jsFixture={jsFixture} />
  </section>;
}

window.addEventListener("error", (evt) => { probe.errors.push(String(evt.error ?? evt.message)); });
window.addEventListener("unhandledrejection", (evt) => {
  probe.errors.push(String((evt as PromiseRejectionEvent).reason));
});

const jsFixture = await buildFixture();
createRoot(document.getElementById("root")!).render(
  <StrictMode><App jsFixture={jsFixture} /></StrictMode>,
);
