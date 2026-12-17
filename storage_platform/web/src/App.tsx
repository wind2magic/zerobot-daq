/**
 * 应用骨架：账号会话、hash 路由、导航守卫与浏览器传输。
 *
 * 约束：
 * - 页面集合与职责对应设计文档 SP-CLIENT-ARCH-001 §3.1；认证模型对应
 *   docs/ui-username-password-auth-design.md §6.2。
 * - 路由只解析调用方给定的目标 hash，不读全局 window.location.hash：守卫等待期间可能
 *   发生新导航，地址、页面状态与已接受地址必须提交同一个值。
 * - 资源页以 `${端点}|${用户}|${项目}` 作为 key 重挂载，旧会话的本地状态不得复用。
 * - ≤900px 时侧边栏是覆盖式抽屉，关闭时背景必须 inert；宽屏是常驻列，不得 inert。
 * - 端点或登录用户变化即取消在途传输，并先给出可见提示与二次确认。
 */

import { Suspense, lazy, useEffect, useMemo, useRef, useState } from "react";
import { createPortal } from "react-dom";
import { ApiClient } from "./api/client";
import {
  getLeaveNotice,
  isNavigationTransition,
  runNavigationTransaction,
  setLeaveNotice,
  subscribeLeaveNotice,
} from "./annotation/navGuard";
import { useNavGuardState } from "./annotation/useNavGuardState";
import { TransferProvider } from "./transfers/TransferProvider";
import { endpointSwitchWarning } from "./transfers/switchGuard";
import { supportsDirectoryDownload, supportsFileDownload } from "./transfers/filesystem";
import { loadEndpoint, saveEndpoint } from "./state/settings";
import { isContractId } from "./annotation/model";
import { AuthProvider, useAuth } from "./auth/AuthProvider";
import { canDo } from "./auth/permissions";
import { LoginPage } from "./pages/Login";
import { ProjectPicker } from "./components/ProjectPicker";
import { Sidebar } from "./components/Sidebar";
import { ProjectSwitcher } from "./components/ProjectSwitcher";
import { usePopoverA11y } from "./components/usePopoverA11y";
import { ErrorBoundary } from "./components/ErrorBoundary";
import type { LineagePageContext } from "./pages/lineage/shared";

// 路由级代码分割：标注工作台、审核队列、抽检报表是体积最大、且必须带“数据包 + 版本”
// 才有意义的三条页面，改为按需加载，首屏只执行外壳与列表 / 详情页。
// 加载期间由下方 Suspense 给出占位卡；chunk 拉取失败抛给外层 ErrorBoundary，
// 与页面渲染异常走同一条恢复路径（切路由时随 resetKey 复位）。
// 首页同样按路由加载：概览卡片与降级逻辑只在首页需要，不应计入外壳入口预算。
const HomePage = lazy(() => import("./pages/Home").then((m) => ({ default: m.HomePage })));
const AnnotationPage = lazy(() =>
  import("./pages/Annotation").then((m) => ({ default: m.AnnotationPage })),
);
// 审核工作台独立分包：问题优先的审核面与标注工作台不共享布局。
const ReviewWorkbenchPage = lazy(() =>
  import("./pages/ReviewWorkbench").then((m) => ({ default: m.ReviewWorkbenchPage })),
);
const ReviewQueuePage = lazy(() => import("./pages/ReviewQueue").then((m) => ({ default: m.ReviewQueuePage })));
const QualityEntryPage = lazy(() => import("./pages/QualityEntry").then((m) => ({ default: m.QualityEntryPage })));
// 抽样入口独立成页：自己选质检包与版本，不再回数据包列表绕一圈。
const SamplingEntryPage = lazy(() =>
  import("./pages/SamplingEntry").then((m) => ({ default: m.SamplingEntryPage })),
);
const SamplingReportPage = lazy(() =>
  import("./pages/SamplingReport").then((m) => ({ default: m.SamplingReportPage })),
);
// 列表/建包/转换中心同样按路由加载：它们带批量操作、文件夹上传与转换表单，
// 首屏（首页/详情）不需要。入口 chunk 预算见 scripts/check_bundle_budget.py。
const PackageListPage = lazy(() =>
  import("./pages/PackageList").then((m) => ({ default: m.PackageListPage })),
);
const CreatePackagePage = lazy(() =>
  import("./pages/CreatePackage").then((m) => ({ default: m.CreatePackagePage })),
);
const ConversionsPage = lazy(() =>
  import("./pages/Conversions").then((m) => ({ default: m.ConversionsPage })),
);
// 传输页带文件夹作业恢复、WASM 摘要与上传编排，改为按路由加载，避免进入首屏入口。
const TransfersPage = lazy(() =>
  import("./pages/Transfers").then((m) => ({ default: m.TransfersPage })),
);

// 系统状态页只在 #/status 查看：带健康轮询与集群成员诊断，首屏不需要，按路由加载。
const SystemStatusPage = lazy(() =>
  import("./pages/SystemStatus").then((m) => ({ default: m.SystemStatusPage })),
);

const UsersPage = lazy(() => import("./pages/Users").then((m) => ({ default: m.UsersPage })));
// AI 模型设置仅管理员可见，且带自己的读取/保存生命周期；按路由加载，不进首屏入口。
const AiOpenAiSettingsPage = lazy(() =>
  import("./pages/AiOpenAiSettings").then((m) => ({ default: m.AiOpenAiSettingsPage })),
);
const TrainingPage = lazy(() => import("./pages/Training").then((m) => ({ default: m.TrainingPage })));
const ActiveLearningPage = lazy(() => import("./pages/ActiveLearning").then((m) => ({ default: m.ActiveLearningPage })));
const CollectionTaskPage = lazy(() => import("./pages/CollectionTask").then((m) => ({ default: m.CollectionTaskPage })));
const PackageDetailPage = lazy(() => import("./pages/PackageDetail").then((m) => ({ default: m.PackageDetailPage })));
// 血缘页面独立分包：查询入口带精确身份表单，报告页带多表与导出，导入/证据/矛盾各自成页。
// 外壳只传连接与会话的纯数据（lineage context），客户端由页面按原始值构造。
const LineageEntryPage = lazy(() =>
  import("./pages/lineage/LineageEntry").then((m) => ({ default: m.LineageEntryPage })),
);
const LineageReportPage = lazy(() =>
  import("./pages/lineage/LineageReport").then((m) => ({ default: m.LineageReportPage })),
);
const LineageImportsPage = lazy(() =>
  import("./pages/lineage/LineageImports").then((m) => ({ default: m.LineageImportsPage })),
);
const LineageImportDetailPage = lazy(() =>
  import("./pages/lineage/LineageImportDetail").then((m) => ({ default: m.LineageImportDetailPage })),
);
const LineageEvidencePage = lazy(() =>
  import("./pages/lineage/LineageEvidence").then((m) => ({ default: m.LineageEvidencePage })),
);
const LineageConflictsPage = lazy(() =>
  import("./pages/lineage/LineageConflicts").then((m) => ({ default: m.LineageConflictsPage })),
);
const LineageConflictDetailPage = lazy(() =>
  import("./pages/lineage/LineageConflicts").then((m) => ({ default: m.LineageConflictDetailPage })),
);
// 操作说明是纯静态长文档，按路由懒加载：不占首屏入口，只读用户也能直接打开。
const OperationsManual = lazy(() =>
  import("./help/OperationsManual").then((m) => ({ default: m.OperationsManual })),
);

const FeedbackReceiptsPage = lazy(() => import("./pages/FeedbackReceipts").then((m) => ({ default: m.FeedbackReceiptsPage })));
export type Page =
  | "home"
  | "packages"
  | "new-package"
  | "transfers"
  | "conversions"
  | "status"
  | "annotation"
  | "review"
  | "sampling"
  | "training"
  | "active-learning"
  | "collection-tasks"
  | "feedback-receipts"
  | "users"
  | "ai-openai-settings"
  | "lineage"
  | "lineage-query"
  | "lineage-imports"
  | "lineage-import"
  | "lineage-evidence"
  | "lineage-conflicts"
  | "lineage-conflict"
  | "manual"
  | "invalid";

/**
 * 解析目标 hash，得到页面类型与包 / 版本 / 集号上下文。
 *
 * - §8.3：hash 路由的 packageId 必须是 32 位小写十六进制。非法 ID 返回 invalid 且不发起
 *   任何请求；`..`、空段或任意字符串都不能拼进 API 路径再依赖编码兜底
 *   （`encodeURIComponent("..")` 仍是 `..`）。
 * - 版本 / 集号只在省略时取默认值；显式给出但非法（1abc、Infinity、0、负数）判为
 *   invalid，不回落到另一个合法版本。
 * - 只解析传入值，不读全局 window.location.hash：守卫等待期间可能发生新导航。
 * - 导出供路由契约测试直接驱动，不必启动整个应用。
 *
 * @param strHash 含或不含前导 `#` 的 hash 片段。
 * @returns 页面类型与可选的包 / 版本 / 集号；无法解析时为 invalid。
 */
export function readHash(strHash: string): {
  page: Page;
  packageId?: string;
  version?: number;
  episode?: number;
  lineageId?: string;
} {
  const hash = strHash.replace(/^#\/?/, "");
  // 显式给出但非法的版本号判无效，避免用户落到另一个合法版本上编辑或发布。
  const isValidVersion = (strValue: string | undefined): boolean =>
    strValue !== undefined && strValue !== "" &&
    Number.isSafeInteger(Number(strValue)) && Number(strValue) > 0;
  const parseOptionalVersion = (strValue: string | undefined): number | undefined =>
    strValue === undefined || strValue === "" ? undefined : Number(strValue);
  const parseEpisode = (strValue: string | undefined): number | undefined => {
    if (strValue === undefined || strValue === "") return undefined;
    const nEpisode = Number(strValue);
    return Number.isSafeInteger(nEpisode) && nEpisode >= 0 ? nEpisode : undefined;
  };
  // 抽检与质量报表：sampling/<package>/<version>。
  if (hash.startsWith("sampling/")) {
    const vParts = hash.slice("sampling/".length).split("/");
    if (isContractId(vParts[0]) && (vParts[1] === undefined || isValidVersion(vParts[1]))) {
      return { page: "sampling", packageId: vParts[0], version: parseOptionalVersion(vParts[1]) ?? 1 };
    }
    return { page: "invalid" };
  }
  // 审核队列：review/<package>/<version>；第三段（集号）为单集审核工作台。
  // 只带包与版本时仍是队列页，保持既有链接可用。
  if (hash.startsWith("review/")) {
    const vParts = hash.slice("review/".length).split("/");
    if (isContractId(vParts[0]) && (vParts[1] === undefined || isValidVersion(vParts[1]))) {
      const jsReview: { page: Page; packageId: string; version: number; episode?: number } = {
        page: "review",
        packageId: vParts[0],
        version: parseOptionalVersion(vParts[1]) ?? 1,
      };
      if (vParts.length > 2) {
        const nEpisode = parseEpisode(vParts[2]);
        if (nEpisode === undefined) return { page: "invalid" };
        jsReview.episode = nEpisode;
      }
      return jsReview;
    }
    return { page: "invalid" };
  }
  // 标注工作台：annotation/<package>/<version>/<episode>（§7 从版本详情进入）。
  if (hash.startsWith("annotation/")) {
    const vParts = hash.slice("annotation/".length).split("/");
    if (isContractId(vParts[0]) && (vParts[1] === undefined || isValidVersion(vParts[1]))) {
      const nEpisode = parseEpisode(vParts[2]);
      if (vParts.length > 2 && nEpisode === undefined) return { page: "invalid" };
      return {
        page: "annotation",
        packageId: vParts[0],
        version: parseOptionalVersion(vParts[1]) ?? 1,
        episode: nEpisode ?? 0,
      };
    }
    return { page: "invalid" };
  }
  if (hash.startsWith("package/")) {
    const vParts = hash.slice("package/".length).split("/");
    if (isContractId(vParts[0]) && (vParts[1] === undefined || isValidVersion(vParts[1]))) {
      return { page: "packages", packageId: vParts[0], version: parseOptionalVersion(vParts[1]) };
    }
    return { page: "invalid" };
  }
  // 无参数落地路由：侧栏的标注 / 审核 / 抽样入口没有数据包上下文，先落到引导页，
  // 再由用户从数据包详情带包与版本进入上面三条带参数的路由。
  // 只认精确路径：`annotation/`（空段）仍走上面的非法 ID 分支，不在这里兜底成落地页，
  // 否则非法地址会被静默判成合法页面。
  if (hash === "annotation") return { page: "annotation" };
  if (hash === "review") return { page: "review" };
  if (hash === "sampling") return { page: "sampling" };
  if (hash === "packages") return { page: "packages" };
  if (hash === "packages/new") return { page: "new-package" };
  if (hash === "transfers") return { page: "transfers" };
  // 转换中心可带输入包与固定版本：保留用户从列表行点进来的版本上下文。
  if (hash.startsWith("conversions/")) {
    const vParts = hash.slice("conversions/".length).split("/");
    if (isContractId(vParts[0]) && (vParts[1] === undefined || isValidVersion(vParts[1]))) {
      return { page: "conversions", packageId: vParts[0], version: parseOptionalVersion(vParts[1]) };
    }
    return { page: "invalid" };
  }
  if (hash === "conversions") return { page: "conversions" };
  if (hash === "training") return { page: "training" };
  if (hash === "active-learning") return { page: "active-learning" };
  if (hash === "collection-tasks") return { page: "collection-tasks" };
  if (hash === "users") return { page: "users" };
  if (hash === "ai-openai-settings") return { page: "ai-openai-settings" };
  if (hash === "feedback-receipts") return { page: "feedback-receipts" };
  if (hash === "status") return { page: "status" };
  // 操作说明：纯静态说明页，不需要项目上下文。
  if (hash === "manual") return { page: "manual" };
  // 血缘路由（§15.2）：所有详情 ID 都是平台不透明 32hex；非法段判 invalid，
  // 绝不把任意字符串拼进 API 路径再依赖编码兜底。
  if (hash === "lineage") return { page: "lineage" };
  if (hash === "lineage/imports") return { page: "lineage-imports" };
  if (hash === "lineage/conflicts") return { page: "lineage-conflicts" };
  if (hash.startsWith("lineage/queries/")) {
    const strId = hash.slice("lineage/queries/".length);
    if (isContractId(strId)) return { page: "lineage-query", lineageId: strId };
    return { page: "invalid" };
  }
  if (hash.startsWith("lineage/imports/")) {
    const strId = hash.slice("lineage/imports/".length);
    if (isContractId(strId)) return { page: "lineage-import", lineageId: strId };
    return { page: "invalid" };
  }
  if (hash.startsWith("lineage/evidence/")) {
    const strId = hash.slice("lineage/evidence/".length);
    if (isContractId(strId)) return { page: "lineage-evidence", lineageId: strId };
    return { page: "invalid" };
  }
  if (hash.startsWith("lineage/conflicts/")) {
    const strId = hash.slice("lineage/conflicts/".length);
    if (isContractId(strId)) return { page: "lineage-conflict", lineageId: strId };
    return { page: "invalid" };
  }
  if (hash.startsWith("lineage")) return { page: "invalid" };
  return { page: "home" };
}

/**
 * 应用根组件。
 *
 * Props：无。
 *
 * - 端点经 sessionStorage 记忆（非敏感值）。
 * - 账号会话由 AuthProvider 管理；这里只把端点变化透传给外壳。
 */
export function App() {
  const [endpoint, setEndpoint] = useState(() => loadEndpoint());
  return (
    <AuthProvider endpoint={endpoint}>
      <Shell endpoint={endpoint} onEndpointChange={setEndpoint} />
    </AuthProvider>
  );
}

// 窄屏判定（§9）：≤900px 时侧边栏是覆盖式抽屉，关闭时背景元素必须 inert，Tab 不能
// 进入屏外导航；宽屏时侧边栏是常驻列，不得 inert。用 matchMedia 跟踪，宽窄变化时由
// Shell 释放或恢复 modal 状态。
function useNarrowScreen(): boolean {
  const [bNarrow, setBNarrow] = useState(
    () => typeof window.matchMedia === "function" && window.matchMedia("(max-width: 900px)").matches,
  );
  useEffect(() => {
    if (typeof window.matchMedia !== "function") return;
    const mq = window.matchMedia("(max-width: 900px)");
    const onChange = () => setBNarrow(mq.matches);
    mq.addEventListener?.("change", onChange);
    return () => mq.removeEventListener?.("change", onChange);
  }, []);
  return bNarrow;
}

/**
 * 渲染无权限占位卡。
 *
 * Props 要点：
 * - `strLabel`：权限名称，拼进标题“没有…权限”。
 *
 * 服务端仍会逐请求复核授权，这里的拦截只是界面提示。
 */
function NoPermission({ strLabel }: { strLabel: string }) {
  return (
    <section className="card" role="alert">
      <h2>没有{strLabel}权限</h2>
      <p className="muted">请联系项目管理员授予对应权限；服务端仍会逐请求复核授权。</p>
    </section>
  );
}

/**
 * 渲染外壳：侧边栏、顶栏、连接设置与当前路由页面。
 *
 * Props 要点：
 * - `endpoint`：API 端点；变化会重建 ApiClient 与 AuthClient。
 * - `onEndpointChange`：端点切换回调，由根组件的 state 承接。
 *
 * - 无参数的标注 / 审核 / 抽样入口只做引导，不发后端请求，也不猜默认包：猜包会把用户
 *   没在看的版本当成当前工作对象，跨项目时更会读到别的项目的状态。
 * - 资源页 key 含会话身份，切换端点 / 用户 / 项目即重挂载。
 */
function Shell({
  endpoint,
  onEndpointChange,
}: {
  endpoint: string;
  onEndpointChange: (next: string) => void;
}) {
  const { session, ready, logout, onUnauthorized, refreshSession } = useAuth();
  const [page, setPage] = useState<{
    page: Page;
    packageId?: string;
    version?: number;
    episode?: number;
    lineageId?: string;
  }>(() => readHash(window.location.hash));
  // 侧边栏折叠是纯 UI 偏好（非敏感），存 localStorage 跨会话保留；
  // 移动端抽屉是会话内临时状态，不入存储。
  const [navCollapsed, setNavCollapsed] = useState(
    () => localStorage.getItem("sp.sidebar") === "1",
  );
  const [drawerOpen, setDrawerOpen] = useState(false);
  // 窄屏判定：抽屉只在窄屏是覆盖层，此时才需要 inert/Escape/焦点圈定（§9）。
  const bNarrow = useNarrowScreen();
  const burgerRef = useRef<HTMLButtonElement>(null);
  const drawerRef = useRef<HTMLElement | null>(null);
  // 连接配置弹层与其触发按钮：弹层辅助功能（usePopoverA11y）需要归还焦点到触发器。
  const settingsRef = useRef<HTMLElement | null>(null);
  const settingsBtnRef = useRef<HTMLButtonElement>(null);
  // 宽屏转换时释放 modal 状态（§9）：从窄屏拖到宽屏后，抽屉不再是覆盖层，必须清除
  // "打开"状态，否则背景会永久被 inert（宽屏下侧边栏是常驻列，绝不能 inert）。
  useEffect(() => {
    if (!bNarrow && drawerOpen) setDrawerOpen(false);
  }, [bNarrow, drawerOpen]);
  // 连接设置仅包含 API 端点，传输直接使用当前账号权限。
  const [showSettings, setShowSettings] = useState(false);
  const [endpointDraft, setEndpointDraft] = useState(endpoint);
  // 在途传输数由 TransferProvider 经 onActiveChange 自下而上上报。
  // 切换端点会重挂 Provider 并取消这些作业；有在途作业时必须先提示再二次确认。
  const [nTransferActive, setNTransferActive] = useState(0);
  const [nTransferInterrupted, setNTransferInterrupted] = useState(0);
  const [bSwitchConfirm, setBSwitchConfirm] = useState(false);
  // 顶栏能力标签读取真实浏览器能力，不取健康状态：不支持时如实标为受限或不可用。
  const [jsTransferCap, setTransferCap] = useState<{
    strLabel: string; strTone: string; strTitle: string;
  }>({ strLabel: "浏览器传输检测中…", strTone: "off", strTitle: "正在检测浏览器文件写入能力" });
  useEffect(() => {
    const bDir = supportsDirectoryDownload();
    const bFile = supportsFileDownload();
    setTransferCap(bDir
      ? { strLabel: "浏览器传输 · 完整", strTone: "ok",
          strTitle: "支持目录写入、断点续传与整包下载" }
      : bFile
        ? { strLabel: "浏览器传输 · 受限", strTone: "warn",
            strTitle: "仅支持单文件保存；整包与大文件需要 Chrome/Edge 的目录写入能力" }
        : { strLabel: "浏览器传输不可用", strTone: "off",
            strTitle: "当前浏览器不支持文件写入，请使用 HTTPS 下的 Chrome 或 Edge" });
  }, []);
  // 登出失败提示：服务端登出失败时不清状态，向用户显示失败以重试。
  const [logoutError, setLogoutError] = useState<string | null>(null);
  // 离开提示（§8.1）：离开动作在卸载前执行，其失败提示无法由已卸载的页面展示；
  // 因此用模块级通道订阅，在这里呈现（如“租约可能保留至到期”），可手动关闭。
  const [strLeaveNotice, setStrLeaveNoticeState] = useState<string | null>(getLeaveNotice);
  useEffect(() => subscribeLeaveNotice(() => setStrLeaveNoticeState(getLeaveNotice())), []);
  const project = session?.current_project_id ?? "";
  // 页面会话身份：资源页的组件状态（草稿 revision、撤销栈、清单缓存、租约）必须随
  // “端点 + 登录用户 + 当前项目”变化而重挂载，否则切换项目后旧缓存会被复用。
  // 身份不含 api 对象与 CSRF token：普通客户端重建或令牌刷新不应清掉编辑。
  const strSessionKey =
    `${endpoint}|${session?.user?.id ?? ""}|${session?.current_project_id ?? ""}`;
  // 导航过渡（冻结）状态：事务进行中禁用导航入口，避免用户在守卫等待保存时继续编辑
  // 或再次点击切换。
  const bNavBusy = useNavGuardState(isNavigationTransition);
  // 当前地址（含浏览器补上的 '#'）：与 hashchange 比对即可区分"本应用发起的导航"
  // 与"浏览器前进/后退/手改地址"，后者也要过页面守卫。
  const strHashRef = useRef(window.location.hash);
  // 外部 hash 事件的请求编号：每个 hashchange 事件递增。事务被守卫
  // 拒绝后要回滚地址（replaceState 写回已接受地址），但只有仍是该事件最新编号时
  // 才允许回滚——否则一次更晚的、已被接受的导航会被旧事务的迟到回滚覆盖。
  const nHashEventRef = useRef(0);

  // 应用内导航统一出口：守卫检查与地址 / 路由切换在同一个导航事务里完成，
  // 核验通过后同步切换，两者之间不留 await 窗口。
  const navigateHash = async (strHash: string): Promise<boolean> =>
    runNavigationTransaction(() => {
      // window.location.hash 会自动补上前导 '#'；strHashRef 记录已接受的地址，必须与它
      // 同形，否则 onHash 的自设地址判等失效，每次自设导航都多触发一次 hashchange。
      const strTarget = strHash.startsWith("#") ? strHash : `#${strHash}`;
      window.location.hash = strTarget;
      strHashRef.current = window.location.hash;
      setPage(readHash(strTarget));
    });

  useEffect(() => {
    const onHash = () => {
      const strNext = window.location.hash;
      if (strNext === strHashRef.current) return;  // 我们自己设的地址
      const nEvent = ++nHashEventRef.current;
      void (async () => {
        const bChanged = await runNavigationTransaction(() => {
          strHashRef.current = strNext;
          setPage(readHash(strNext));
        });
        if (!bChanged && nEvent === nHashEventRef.current) {
          // 守卫拒绝且此后无更新的 hash 事件：把地址改回去（replaceState 不触发
          // hashchange，不会形成循环）。若有更新的已接受导航，绝不回滚覆盖它。
          window.history.replaceState(
            null, "", `${window.location.pathname}${window.location.search}${strHashRef.current}`,
          );
        }
      })();
    };
    window.addEventListener("hashchange", onHash);
    return () => window.removeEventListener("hashchange", onHash);
  }, []);

  // 连接配置弹层辅助功能：与 ProjectSwitcher 同一种弹层同一种键盘行为——打开移焦、
  // Escape/外点关闭并归还焦点、Tab 在面板内循环。抽成共享 usePopoverA11y 后两处复用。
  usePopoverA11y({
    bOpen: showSettings,
    refPanel: settingsRef,
    refTrigger: settingsBtnRef,
    fnClose: () => setShowSettings(false),
    // 触发按钮本身的点击不算"外部"（否则点按钮会先被外点关闭、又被 onClick 打开）。
    fnIgnoreOutside: (t) => t.closest(".topbar-right > button") !== null,
  });

  // 抽屉辅助功能（§9）：Escape 关闭并归还焦点；打开时把焦点移到抽屉内首个可聚焦项并
  // 圈定（Tab 在抽屉内循环，Shift+Tab 反向）；关闭或切宽屏时复位。
  useEffect(() => {
    if (!drawerOpen || !bNarrow) return;
    const elDrawer = drawerRef.current;
    const strSelector =
      'button:not([disabled]), [href], input:not([disabled]), select:not([disabled]), ' +
      'textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';
    const first = elDrawer?.querySelector<HTMLElement>(strSelector);
    first?.focus();
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        e.preventDefault();
        setDrawerOpen(false);
        burgerRef.current?.focus();
        return;
      }
      if (e.key !== "Tab") return;
      const vItems = elDrawer
        ? Array.from(elDrawer.querySelectorAll<HTMLElement>(strSelector))
        : [];
      if (vItems.length === 0) return;
      const elFirst = vItems[0];
      const elLast = vItems[vItems.length - 1];
      const elActive = document.activeElement as HTMLElement | null;
      // 圈定焦点：Shift+Tab 在首项 → 跳到末项；Tab 在末项 → 回到首项。
      if (e.shiftKey && (elActive === elFirst || !elDrawer?.contains(elActive))) {
        e.preventDefault();
        elLast.focus();
      } else if (!e.shiftKey && (elActive === elLast || !elDrawer?.contains(elActive))) {
        e.preventDefault();
        elFirst.focus();
      }
    };
    window.addEventListener("keydown", onKey);
    return () => {
      window.removeEventListener("keydown", onKey);
      // 关闭（或切宽屏）后把焦点归还汉堡触发器，避免焦点停留在已 inert 的抽屉内。
      if (bNarrow && document.activeElement && elDrawer?.contains(document.activeElement)) {
        burgerRef.current?.focus();
      }
    };
  }, [drawerOpen, bNarrow]);

  // 业务客户端记忆连接与会话：端点、当前项目与 CSRF 变化时重建。
  // 401 时 onUnauthorized 清理会话（不重放写请求，§6.3）。
  // project/user 让每个请求显式绑定"本页当前项目与登录用户"。
  // 当前项目权限单独提取并用内容比较去重：refreshSession 每次都会返回新的 session 对象
  // 与新的 projects 数组，若把数组引用放进 api 的依赖，权限刷新会重建 api，
  // 进而让所有依赖 api 的 effect 重跑（能力探测、采集任务探测、血缘上下文…），
  // 表现为请求风暴与整页闪烁。这里只依赖权限的序列化值，内容不变则引用不变。
  const strPermissionsKey = JSON.stringify(
    session?.projects.find((jsProject) => jsProject.project_id === project)?.permissions ?? null,
  );
  const vPermissions = useMemo(
    () =>
      session?.projects.find((jsProject) => jsProject.project_id === project)?.permissions,
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [strPermissionsKey],
  );

  const api = useMemo(
    () =>
      new ApiClient({
        endpoint,
        project,
        user: session?.user.id ?? "",
        csrfToken: session?.csrf_token ?? "",
        admin: session?.user.admin ?? false,
        permissions: vPermissions,
        onPermissionsChanged: (strEndpoint) => { void refreshSession(strEndpoint); },
        onCsrfFailed: () => {
          void refreshSession();
        },
        onUnauthorized,
      }),
    [endpoint, project, session?.csrf_token, session?.user.id, session?.user.admin, vPermissions, refreshSession, onUnauthorized],
  );

  // 采集任务能力：入口不静态引入采集任务模块（P1-10 预算），按需动态导入探测一次。
  // - 只有「启用」才在侧栏给出入口；请求成功但字段不为 true 一律视为不可用。
  // - api 变化（切换端点/项目/用户）即重探，旧实例的迟到响应由 signal 与实例比对丢弃。
  const [bCollectionTasks, setBCollectionTasks] = useState(false);
  // 探测一旦被服务端拒绝（403 forbidden），本次会话就不再重试：
  // 403 是"这个用户/项目没有该能力"的终态，不是可恢复错误。
  // 不设这个闸门会形成死循环——403 → onPermissionsChanged → refreshSession →
  // 新 session 对象 → api 重建 → effect 重跑 → 再探 → 再 403，表现为请求风暴与画面闪烁。
  const setProbedRef = useRef<Set<string>>(new Set());
  useEffect(() => {
    const hAbort = new AbortController();
    // 空项目直接关闭；否则动态加载探测模块（不进入口 chunk）。
    setBCollectionTasks(false);
    if (!project) return;
    // 键含端点与项目：只对"同一个判定对象"去重，换项目/端点仍会重新探测。
    const strProbeKey = `${endpoint}|${project}`;
    if (setProbedRef.current.has(strProbeKey)) return;
    void import("./collection/taskApi")
      .then((m) => m.probeCapability(api, hAbort.signal))
      .then(setBCollectionTasks, () => {
        // 失败的探测同样记入已探测集合：可恢复错误也没必要让用户看请求风暴。
        setProbedRef.current.add(strProbeKey);
        setBCollectionTasks(false);
      });
    return () => hAbort.abort();
    // api 有意不入依赖：它随 session 刷新而重建，但能力判定只认"端点 + 项目"。
    // 把 api 放进来会让权限刷新把探测重新点燃，这正是闪烁的成因。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [endpoint, project]);

  // 血缘页面只接收连接/会话的纯数据；客户端由页面在自身模块内构造（不把客户端实例
  // 传进外壳，路由 stub 渲染外壳时不需要真实客户端实现）。
  const lineageContext = useMemo<LineagePageContext>(
    () => ({
      endpoint,
      project,
      user: session?.user.id ?? "",
      csrfToken: session?.csrf_token ?? "",
      onUnauthorized,
      onRefreshSession: (strEndpoint?: string) => {
        void refreshSession(strEndpoint);
      },
      // 只暴露查询函数，不把整个 ApiClient 传进血缘页：报告页需要据此决定是否显示
      // 清理/管理入口（data.manage），与服务端最终裁决保持一致。
      hasPermission: (strPermission: string) => api.hasPermission(strPermission),
    }),
    [endpoint, project, session?.user.id, session?.csrf_token, onUnauthorized, refreshSession, api],
  );

  useEffect(() => {
    if (showSettings) {
      setEndpointDraft(endpoint);
      // 每次重开设置面板都回到"未确认"状态：上一次的确认不能替新一次切换背书。
      setBSwitchConfirm(false);
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [showSettings]);

  const navigate = (p: Page) => {
    // 侧栏导航同样要过页面守卫（标注工作台未保存草稿），被拒时留在原地。
    void navigateHash(p === "home" ? "" : `/${p}`).then((bOk) => {
      if (bOk) setDrawerOpen(false); // 移动端抽屉：选完目的地即回内容
    });
  };

  const toggleNav = () => {
    setNavCollapsed((v) => {
      const next = !v;
      localStorage.setItem("sp.sidebar", next ? "1" : "0");
      return next;
    });
  };

  // 启动恢复会话期间不渲染登录页，避免有效 Cookie 下闪一下登录页。
  if (!ready) {
    return (
      <div className="app">
        <div className="login-scene">
          <p className="muted">正在恢复会话…</p>
        </div>
      </div>
    );
  }
  if (session === null) {
    return <LoginPage endpoint={endpoint} onEndpointChange={onEndpointChange} />;
  }

  const bHasProject = project !== "";
  // 端点确实改变且仍有在途传输时给出可见提示（纯函数，便于契约测试）。
  // 提示随渲染出现，不必等到点击；点击后还要再确认一次才真正切换。
  const strSwitchWarning = endpointSwitchWarning(endpointDraft, endpoint, nTransferActive);

  return (
    // key 含端点与登录用户：二者任一变化即整树重挂并取消在途传输。
    //
    // - 每个传输请求绑定提交时的端点、用户与 CSRF：跨会话继续跑只会写向旧端点，或在新
    //   会话下被鉴权拒绝，因此切换即取消。
    // - 取消不允许静默：TransferProvider 上报在途数，端点确实改变时设置面板先提示并
    //   要求二次确认（transfers/switchGuard.ts）。
    // - 退出登录是显式结束会话，其取消属于预期行为，不另设确认。
    <TransferProvider
      key={`${endpoint}:${session.user.id}`}
      strEndpoint={endpoint}
      strUserId={session.user.id}
      onActiveChange={setNTransferActive}
      onInterruptedChange={setNTransferInterrupted}
    >
    <div className={`app${navCollapsed ? " nav-collapsed" : ""}`}>
      <a
        className="skip-link"
        href="#main-content"
        onClick={(e) => {
          e.preventDefault();
          document.getElementById("main-content")?.focus();
        }}
      >
        跳到主要内容
      </a>
      <Sidebar
        allowed={(strPage) => strPage === "collection-tasks" ? bHasProject && bCollectionTasks && canDo(api, "data.read") : strPage === "active-learning" || strPage === "feedback-receipts" || strPage === "lineage" ? bHasProject && canDo(api, "data.read") : strPage === "users" ? api.isAdmin : strPage === "ai-openai-settings" ? api.isAdmin : strPage === "training" ? canDo(api, "training.deliver") : strPage === "annotation" ? canDo(api, "annotation.edit") : strPage === "review" || strPage === "sampling" ? canDo(api, "quality.review") : strPage === "conversions" ? canDo(api, "data.convert") : true}
        active={page.page}
        collapsed={navCollapsed}
        open={drawerOpen}
        // 窄屏抽屉关闭时侧边栏在屏外：inert + aria-hidden 让 Tab 与读屏都不进入（§9）。
        // 宽屏时侧边栏是常驻列，绝不 inert。
        inert={bNarrow && !drawerOpen}
        innerRef={drawerRef}
        onToggle={toggleNav}
        onNavigate={navigate}
      />
      {drawerOpen && bNarrow && (
        <div
          className="sidebar-backdrop"
          onClick={() => setDrawerOpen(false)}
          aria-hidden="true"
        />
      )}
      {/* 抽屉打开时背景内容 inert：Tab 不能跑到抽屉后面的页面（§9）。React 18 类型未声明
          inert，且对未知属性不渲染布尔 true——传空串得到 `inert=""`。 */}
      <div className="main-col" {...({ inert: (bNarrow && drawerOpen) ? "" : undefined } as { inert?: string })}>
      <header className="topbar">
        <button
          ref={burgerRef}
          className="nav-burger"
          aria-label="打开导航"
          aria-expanded={drawerOpen}
          onClick={() => setDrawerOpen(true)}
        >
          <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round">
            <path d="M2.5 4h11M2.5 8h11M2.5 12h11" />
          </svg>
        </button>
        <div className="topbar-right">
          <ProjectSwitcher />
          <span className="user-chip" title={session.user.username}>
            {session.user.display_name || session.user.username}
          </span>
          <span className={`transfer-chip ${jsTransferCap.strTone}`} title={jsTransferCap.strTitle}>{jsTransferCap.strLabel}</span>
          {/* 窄屏顶栏一行只放得下三项，这两项按钮在 ≤640px 收起为图标 +
              读屏可达的完整名称（.visually-hidden 保留可访问名称，不删字）。 */}
          <button
            ref={settingsBtnRef}
            className="topbar-action"
            aria-expanded={showSettings}
            onClick={() => setShowSettings((v) => !v)}
          >
            <svg className="topbar-ico" width="16" height="16" viewBox="0 0 16 16" fill="none"
              stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" aria-hidden="true">
              <path d="M2 5h12M2 11h12" />
              <circle cx="10" cy="5" r="1.9" fill="var(--material-card)" />
              <circle cx="6" cy="11" r="1.9" fill="var(--material-card)" />
            </svg>
            <span className="topbar-label">连接…</span>
          </button>
          <button
            className="topbar-action"
            disabled={bNavBusy}
            onClick={() => {
              // 退出登录会卸载标注工作台，因此走导航事务：守卫检查与实际登出在同一事务里，
              // 否则未保存的草稿既不保存也不提示就被丢弃。事务 await 登出完成后再解冻。
              void runNavigationTransaction(async () => {
                setLogoutError(null);
                try {
                  await logout();
                } catch (e) {
                  setLogoutError(e instanceof Error ? e.message : String(e));
                }
              });
            }}
          >
            <svg className="topbar-ico" width="16" height="16" viewBox="0 0 16 16" fill="none"
              stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round" aria-hidden="true">
              <path d="M6.5 3H4a1 1 0 0 0-1 1v8a1 1 0 0 0 1 1h2.5M10 5.5 12.5 8 10 10.5M12.2 8H6.2" />
            </svg>
            <span className="topbar-label">退出登录</span>
          </button>
          {/* 连接配置挂在 body 上而不是 .topbar 里：顶栏是 sticky + backdrop-filter，
              自建合成层并裁切内容，弹层若留在里面，手机端从顶栏底缘向下展开的浮层
              会有一半被顶栏裁掉（平板/手机实测）。挂到 body 后仍靠 .settings 的
              position: fixed 贴着触发按钮的顶栏定位，桌面外观不变。 */}
          {showSettings && createPortal((
            <section className="settings" aria-label="连接配置" ref={settingsRef} role="dialog">
              <h2>连接配置</h2>
              <label>
                API 端点（留空 = 同源，经 Web 服务器/开发代理转发）
                <input
                  value={endpointDraft}
                  placeholder="https://storage.internal 或留空"
                  onChange={(e) => {
                    setEndpointDraft(e.target.value);
                    // 改了目标端点，之前的确认作废（不能替新目标背书）。
                    setBSwitchConfirm(false);
                  }}
                />
              </label>
              {strSwitchWarning && (
                <p className="banner warn" role="status">
                  {strSwitchWarning}
                  {bSwitchConfirm
                    ? " 已确认切换：再点一次按钮执行。"
                    : " 请确认后再点击按钮（需二次确认）。"}
                </p>
              )}
              <div className="row">
                <button
                  className="primary"
                  disabled={bNavBusy}
                  onClick={() => {
                    // 切换端点会重建 AuthClient，AuthProvider 随之恢复会话并卸载标注工作台，
                    // 自动保存计时器一并取消。因此走导航事务：守卫检查、端点持久化与
                    // onEndpointChange 在同一受保护动作内，核验通过后才同步落盘并切换。
                    const strNext = endpointDraft.trim();
                    // 有在途传输时不允许一次点击就静默取消：第一次点击只进入确认态
                    // （提示条已给出取消数量与后果），第二次才执行切换。
                    if (strSwitchWarning !== null && !bSwitchConfirm) {
                      setBSwitchConfirm(true);
                      return;
                    }
                    void runNavigationTransaction(() => {
                      saveEndpoint(strNext);
                      onEndpointChange(strNext);
                      setBSwitchConfirm(false);
                      setShowSettings(false);
                    });
                  }}
                >
                  {strSwitchWarning === null
                    ? "保存"
                    : bSwitchConfirm
                      ? "确认切换并取消传输"
                      : "切换端点…"}
                </button>
              </div>
            </section>
          ), document.body)}
        </div>
      </header>

      {logoutError && (
        <p className="error topbar-error">退出失败：{logoutError}（会话仍有效，请重试）</p>
      )}
      {strLeaveNotice && (
        <p className="banner warn topbar-error">
          {strLeaveNotice}
          <button onClick={() => setLeaveNotice(null)}>知道了</button>
        </p>
      )}

      <main id="main-content" tabIndex={-1}>
        {/* 边界放在 main 内、包住页面内容：兜底卡片沿用版心与内边距，
            且随导航（resetKey）自动复位，不因一次渲染异常卡死整个应用。 */}
        <ErrorBoundary
          resetKey={`${page.page}:${page.packageId ?? ""}:${page.version ?? ""}:${page.episode ?? ""}:${page.lineageId ?? ""}`}
        >
          <Suspense
            fallback={
              <section className="card">
                <p className="muted">正在加载页面…</p>
              </section>
            }
          >
            {page.page === "users" ? <UsersPage key={`${strSessionKey}|users`} api={api} /> : page.page === "ai-openai-settings" ? (
              // 管理员全局配置：不依赖当前项目，放在项目选择之前；非管理员不发请求、
              // 不渲染表单（页面自身也会再判一次）。
              api.isAdmin
                ? <AiOpenAiSettingsPage key={`${strSessionKey}|ai-openai-settings`} api={api} />
                : <NoPermission strLabel="管理员" />
            ) : page.page === "manual" ? (
              <OperationsManual />
            ) : !bHasProject ? (
              // 没有当前项目时不渲染数据页：先选项目（§6.3），不自动选择第一个项目。
              <ProjectPicker />
            ) : page.page === "active-learning" ? (
              canDo(api, "data.read") ? <ActiveLearningPage key={`${strSessionKey}|active-learning`} api={api} /> :
                <section className="card"><p>没有当前项目的读取权限。</p></section>
            ) : page.page === "collection-tasks" ? (
              // 直接访问也要能落到「能力未开启」的说明页：页面自己读能力并给只读或闸门文案。
              canDo(api, "data.read") ? <CollectionTaskPage key={`${strSessionKey}|collection-tasks`} api={api} /> :
                <section className="card"><p>没有当前项目的读取权限。</p></section>
            ) : page.page === "training" ? <TrainingPage key={`${strSessionKey}|training`} api={api} onOpen={(strPackage, nVersion, nEpisode) => void navigateHash(`/review/${strPackage}/${nVersion}/${nEpisode}`)} /> : page.page === "new-package" && !api.hasPermission("data.manage") ? <section className="card"><p>没有数据管理权限。</p></section> : page.page === "home" ? (
              // key 按会话身份隔离：切换端点/用户/项目时强制重挂载，
              // 丢弃旧项目在途请求的迟到响应，避免其写入新项目的界面。
              <HomePage
                key={`${strSessionKey}|home`}
                api={api}
                onNavigate={navigate}
                nActiveTransfers={nTransferActive}
                nInterruptedTransfers={nTransferInterrupted}
              />
            ) : page.page === "packages" && page.packageId ? (
              <PackageDetailPage
                // key 按包 + 会话身份隔离组件状态：切换包、切换项目/端点/用户时强制重挂载，
                // 避免上一个包或上一个项目的 versions/manifests/openVersion 被复用。
                key={`${strSessionKey}|${page.packageId}|${page.version ?? ""}`}
                api={api}
                project={project}
                packageId={page.packageId}
                initialVersion={page.version}
              />
            ) : page.page === "packages" ? (
              // key 按会话身份隔离：切换端点/用户/项目时强制重挂载数据包列表，清空
              // rows、游标历史、error 与 loading，并从第一页重新请求——切换项目后立即
              // 不再显示旧项目行，且 B 项目的第一次请求绝不携带旧项目的游标。
              <PackageListPage key={`${strSessionKey}|list`} api={api} />
            ) : page.page === "new-package" ? (
              <CreatePackagePage key={`${strSessionKey}|new-package`} api={api} />
            ) : page.page === "transfers" ? (
              // 上传记录从后端读取；api 绑定当前项目与用户，切换项目时 identity 变化 →
              // 页面 effect 重新拉取第一页（不沿用上一个项目的记录）。
              <TransfersPage key={`${strSessionKey}|transfers`} project={project} api={api} />
            ) : page.page === "conversions" ? (
              !canDo(api, "data.convert") ? (
                <section className="card"><h2>没有数据转换权限</h2>
                  <p className="muted">请联系项目管理员授予「数据转换」权限。</p></section>
              ) : (
                <ConversionsPage
                  key={`${strSessionKey}|conversions|${page.packageId ?? ""}|${page.version ?? ""}`}
                  api={api}
                  initialPackageId={page.packageId}
                  initialVersion={page.version}
                />
              )
            ) : page.page === "feedback-receipts" ? (
              canDo(api, "data.read")
                ? <FeedbackReceiptsPage key={`${strSessionKey}|feedback-receipts`} api={api} />
                : <NoPermission strLabel="数据读取" />
            ) : page.page === "lineage" ? (
              <LineageEntryPage
                key={`${strSessionKey}|lineage`}
                lineage={lineageContext}
                onOpenQuery={(strQueryId) => void navigateHash(`/lineage/queries/${strQueryId}`)}
              />
            ) : page.page === "lineage-query" && page.lineageId ? (
              <LineageReportPage
                key={`${strSessionKey}|lineage-query|${page.lineageId}`}
                lineage={lineageContext}
                queryId={page.lineageId}
                onOpenQuery={(strQueryId) => void navigateHash(`/lineage/queries/${strQueryId}`)}
              />
            ) : page.page === "lineage-imports" ? (
              <LineageImportsPage
                key={`${strSessionKey}|lineage-imports`}
                api={api}
                lineage={lineageContext}
                project={project}
                onOpenImport={(strImportId) => void navigateHash(`/lineage/imports/${strImportId}`)}
              />
            ) : page.page === "lineage-import" && page.lineageId ? (
              <LineageImportDetailPage
                key={`${strSessionKey}|lineage-import|${page.lineageId}`}
                api={api}
                lineage={lineageContext}
                importId={page.lineageId}
              />
            ) : page.page === "lineage-evidence" && page.lineageId ? (
              <LineageEvidencePage
                key={`${strSessionKey}|lineage-evidence|${page.lineageId}`}
                lineage={lineageContext}
                evidenceId={page.lineageId}
              />
            ) : page.page === "lineage-conflicts" ? (
              <LineageConflictsPage
                key={`${strSessionKey}|lineage-conflicts`}
                lineage={lineageContext}
              />
            ) : page.page === "lineage-conflict" && page.lineageId ? (
              <LineageConflictDetailPage
                key={`${strSessionKey}|lineage-conflict|${page.lineageId}`}
                api={api}
                lineage={lineageContext}
                conflictId={page.lineageId}
              />
            ) : page.page === "review" && page.packageId && page.episode !== undefined ? (
              !canDo(api, "quality.review") ? <NoPermission strLabel="质检审核" /> : (
              // 单集审核工作台：问题优先（QC 问题列表 + 决策），画面默认隐藏、
              // 点问题区间才弹出子界面。
              <ReviewWorkbenchPage
                key={`${strSessionKey}|review-workbench|${page.packageId}-${page.version}-${page.episode}`}
                api={api}
                packageId={page.packageId}
                version={page.version ?? 1}
                episode={page.episode}
                onBack={() => void navigateHash(`/review/${page.packageId}/${page.version}`)}
                onEpisodeChange={(nEpisode) => {
                  void navigateHash(
                    `/review/${page.packageId}/${page.version}/${nEpisode}`,
                  );
                }}
              />
              )
            ) : page.page === "review" && page.packageId ? (
              !canDo(api, "quality.review") ? <NoPermission strLabel="质检审核" /> : (
              <QualityEntryPage legacyQueue={<ReviewQueuePage api={api} packageId={page.packageId} version={page.version ?? 1} onBack={() => void navigateHash("/review")} onOpenEpisode={(nEpisode) => void navigateHash(`/review/${page.packageId}/${page.version}/${nEpisode}`)} />} key={`${strSessionKey}|review|${page.packageId}-${page.version}`} api={api} mode="review" packageId={page.packageId} onOpen={(strPackage, nVersion, nEpisode, strMode) => void navigateHash(`/${strMode}/${strPackage}/${nVersion}/${nEpisode}`)} />
              )
            ) : page.page === "sampling" && page.packageId ? (
              !canDo(api, "quality.review") ? <NoPermission strLabel="质检审核" /> : (
              <SamplingReportPage
                key={`${strSessionKey}|sampling|${page.packageId}-${page.version}`}
                api={api}
                packageId={page.packageId}
                version={page.version ?? 1}
                onBack={() => void navigateHash("/sampling")}
              />
              )
            ) : page.page === "annotation" && page.packageId ? (
              <AnnotationPage
                // key 含会话身份：项目/端点/用户变化时强制重挂载，清理旧租约、草稿
                // revision、撤销栈与缓存。项目切到"同一 URL"时新项目返回
                // 404 也不会继续展示旧项目数据——靠 remount 即可。
                key={`${strSessionKey}|${page.packageId}-${page.version}-${page.episode}`}
                api={api}
                packageId={page.packageId}
                version={page.version ?? 1}
                episode={page.episode ?? 0}
                onBack={() => void navigateHash("/annotation")}
                onEpisodeChange={(nEpisode) => {
                  void navigateHash(
                    `/annotation/${page.packageId}/${page.version}/${nEpisode}`,
                  );
                }}
              />
            ) : page.page === "annotation" || page.page === "review" || page.page === "sampling" ? (
              // 无参数落地路由（#/annotation、#/review、#/sampling）：标注与审核分别列出
              // 转换后的数据集与已发布标注的数据集，点「标注 / 审核」直接进工作台；
              // 抽样仍以“数据包 + 版本”为单位，保留引导页。
              // key 含会话身份，切项目 / 端点 / 用户时重挂载，避免上一会话的引导态残留。
              page.page === "annotation" ? (
                <QualityEntryPage key={`${strSessionKey}|annotation-entry`} api={api} mode="annotation" onOpen={(strPackage, nVersion, nEpisode, strMode) => void navigateHash(`/${strMode}/${strPackage}/${nVersion}/${nEpisode}`)} />
              ) : page.page === "review" ? (
                canDo(api, "quality.review")
                  ? <QualityEntryPage key={`${strSessionKey}|review-entry`} api={api} mode="review" onOpen={(strPackage, nVersion, nEpisode, strMode) => void navigateHash(`/${strMode}/${strPackage}/${nVersion}/${nEpisode}`)} />
                  : <NoPermission strLabel="质检审核" />
              ) : (
                canDo(api, "quality.review")
                  ? <SamplingEntryPage key={`${strSessionKey}|sampling-entry`} api={api} onOpen={(strPackage, nVersion) => void navigateHash(`/sampling/${strPackage}/${nVersion}`)} />
                  : <NoPermission strLabel="质检审核" />
              )
            ) : page.page === "invalid" ? (
              <section className="card">
                <h2>无效地址</h2>
                <p className="muted">
                  地址中的数据包 ID 必须是 32 位小写十六进制（版本/集号为整数）。已停止发起请求。
                </p>
                <button onClick={() => void navigateHash("/packages")}>返回数据包列表</button>
              </section>
            ) : (
              <SystemStatusPage key={`${strSessionKey}|status`} api={api} />
            )}
          </Suspense>
        </ErrorBoundary>
      </main>
      </div>
    </div>
    </TransferProvider>
  );
}
