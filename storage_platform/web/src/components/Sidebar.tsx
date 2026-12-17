/**
 * 左侧一级导航。
 *
 * - 折叠/展开只对 sidebar 一个元素做 width 过渡：结构性布局变更没有 transform 等价物，
 *   内部文字与图标仍只用 transform/opacity 表达。
 * - 选中态由 `.nav-item.active` 自身承载（--accent-select 实底胶囊 + 白字）；
 *   不再有独立的滑动指示器元素，当前项只用 `aria-current="page"` 标记。
 * - 窄屏（≤900px）为 fixed 抽屉加背景遮罩，用 transform 出入，不触发回流。
 * - 抽屉关闭时整棵子树 `inert` + `aria-hidden`，Tab 与读屏都不得进入。
 */

import { BrandMark } from "./BrandMark";
import { useRef, type ReactNode } from "react";
import type { Page } from "../App";

function Ico({ children }: { children: ReactNode }) {
  return (
    <span className="nav-ico" aria-hidden="true">
      {children}
    </span>
  );
}

const kItems: { key: Page; label: string; icon: ReactNode }[] = [
  {
    key: "home",
    label: "首页",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinejoin="round">
        <path d="M2.5 6.5 8 2l5.5 4.5V13a1 1 0 0 1-1 1h-9a1 1 0 0 1-1-1V6.5Z" />
        <path d="M6 14v-4.5h4V14" />
      </svg>
    ),
  },
  {
    key: "packages",
    label: "数据包",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinejoin="round">
        <path d="M2 5.5 8 2.5l6 3v5l-6 3-6-3v-5Z" />
        <path d="M2 5.5 8 8.5l6-3M8 8.5v6" />
      </svg>
    ),
  },
  {
    key: "feedback-receipts",
    label: "线上反馈",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinejoin="round">
        <path d="M3 2.5h10v11l-2-1.2-3 1.2-3-1.2-2 1.2v-11Z" />
        <path d="M5.5 5.5h5M5.5 8h5" />
      </svg>
    ),
  },
  {
    key: "lineage",
    label: "血缘",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
        <circle cx="3.4" cy="8" r="1.7" />
        <circle cx="12.6" cy="4" r="1.7" />
        <circle cx="12.6" cy="12" r="1.7" />
        <path d="M5.1 8h2.1a2.2 2.2 0 0 0 2.2-2.2c0-1 .9-1.8 1.9-1.8" />
        <path d="M5.1 8h2.1a2.2 2.2 0 0 1 2.2 2.2c0 1 .9 1.8 1.9 1.8" />
      </svg>
    ),
  },
  // 标注/审核/抽样三个入口各自进自己的列表页（#/annotation、#/review、#/sampling），
  // 由入口页选择数据集与版本。侧栏不猜默认包：猜包会读到用户没在看的版本。
  {
    key: "annotation",
    label: "标注",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
        <path d="M3 12.5 10.6 4.9a1.7 1.7 0 0 0-2.4-2.4L2.6 10.1l-.4 2.8 2.8-.4Z" />
        <path d="M9.4 3.6 12.4 6.6" />
      </svg>
    ),
  },
  {
    key: "review",
    label: "审核",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
        <path d="M4 2.5h8a1 1 0 0 1 1 1v9a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1v-9a1 1 0 0 1 1-1Z" />
        <path d="M5.6 6.2 7 7.6l2.6-2.6" />
        <path d="M5.6 11h4.8" />
      </svg>
    ),
  },
  {
    key: "sampling",
    label: "抽样",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round">
        <circle cx="8" cy="8" r="5.4" />
        <circle cx="8" cy="8" r="1.9" />
        <path d="M8 1.3v1.5M8 13.2v1.5M1.3 8h1.5M13.2 8h1.5" />
      </svg>
    ),
  },
  {
    key: "transfers",
    label: "传输",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
        <path d="M5 6.5 2.5 9 5 11.5M2.5 9h7" />
        <path d="M11 4.5 13.5 7 11 9.5M13.5 7h-7" />
      </svg>
    ),
  },
  {
    key: "conversions",
    label: "转换中心",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
        <path d="M13 6.5A5.2 5.2 0 0 0 3.6 4.9M3 9.5a5.2 5.2 0 0 0 9.4 1.6" />
        <path d="M13 2.5v4h-4M3 13.5v-4h4" />
      </svg>
    ),
  },
  { key: "training", label: "训练交付", icon: <span aria-hidden="true">▤</span> },
  { key: "active-learning", label: "主动学习", icon: <span aria-hidden="true">◈</span> },
  { key: "collection-tasks", label: "采集任务", icon: <span aria-hidden="true">▣</span> },
  { key: "users", label: "用户管理", icon: <span aria-hidden="true">♙</span> },
  // 仅管理员可见；入口由 App 的 allowed 闸门控制，页面自身也会复核。
  { key: "ai-openai-settings", label: "AI 设置", icon: <span aria-hidden="true">✦</span> },
  {
    key: "status",
    label: "系统状态",
    icon: (
      <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round">
        <path d="M1.5 8h3l1.5-4 2.5 8 1.5-4h4.5" />
      </svg>
    ),
  },
  { key: "manual", label: "操作说明", icon: <span aria-hidden="true">▤</span> },
];

// 一级项按使用顺序分 4 组：数据查找与交接 → 标注/审核/抽样/训练 → 系统 → 帮助。
// 分组只建立视觉结构，不增加项数；首页独立成组，是总览入口，不属任何工作流。
const kGroups: { label: string; keys: Page[] }[] = [
  { label: "数据", keys: ["packages", "transfers", "conversions", "feedback-receipts", "lineage"] },
  { label: "质量", keys: ["annotation", "review", "sampling", "training", "active-learning", "collection-tasks"] },
  { label: "系统", keys: ["status", "users", "ai-openai-settings"] },
  { label: "帮助", keys: ["manual"] },
];

/**
 * 一级导航栏。
 *
 * Props 要点：
 * - `allowed`：页面白名单，返回 false 的入口不渲染。
 * - `active`：当前页，决定 `.nav-item.active` 选中胶囊与 `aria-current`。
 * - `collapsed`：折叠态；折叠后只剩图标，用 `title` 兜底提示。
 * - `open`：移动端抽屉开关，桌面无效果。
 * - `inert`：窄屏抽屉关闭时置真，屏外导航不可聚焦、不被读屏访问。
 * - `innerRef`：外层 `aside` 的 ref。
 * - `onToggle` / `onNavigate`：折叠与切页回调。
 */
export function Sidebar({
  allowed = () => true,
  active,
  collapsed,
  open = false,
  inert = false,
  innerRef,
  onToggle,
  onNavigate,
}: {
  allowed?: (strPage: Page) => boolean;
  active: Page;
  collapsed: boolean;
  // 移动端抽屉开关（桌面无效果）。
  open?: boolean;
  // 窄屏抽屉关闭时置真：屏外导航必须 inert（并配合 aria-hidden），Tab 与读屏都不得进入（§9）。
  inert?: boolean;
  innerRef?: React.Ref<HTMLElement>;
  onToggle: () => void;
  onNavigate: (page: Page) => void;
}) {
  // 导航项 ref 集合：记录已挂载的按钮节点，供后续定位当前项/测量使用。
  // 回调成对 set/delete，卸载的元素不留在 Map 里（见 web/test_sidebar_refs.mjs）。
  const itemRefs = useRef(new Map<Page, HTMLButtonElement>());

  return (
    <aside
      ref={innerRef}
      className={`sidebar${collapsed ? " collapsed" : ""}${open ? " open" : ""}`}
      // 屏外抽屉：inert 阻止聚焦与命中，aria-hidden 让读屏跳过整棵子树（§9）。
      // React 18 的类型未声明 inert，且对未知属性不渲染布尔 true——传空串得到 `inert=""`。
      {...({ inert: inert ? "" : undefined } as { inert?: string })}
      aria-hidden={inert ? true : undefined}
    >
      <div className="side-brand">
        <span className="side-logo">
          <BrandMark size={26} />
        </span>
        <span className="side-title">采集数据存储平台</span>
      </div>

      <nav className="side-nav" aria-label="主导航">
        <div className="nav-list">
          {(() => {
            const renderItem = (item: (typeof kItems)[number]) => (
              <button
                key={item.key}
                ref={(el) => {
                  // ref 回调卸载时以 null 调用。只 set 不 delete 会让 Map 一直持有已卸载的
                  // 按钮节点，每次切页/抽屉重挂就多留一个 detached 元素。
                  if (el !== null) itemRefs.current.set(item.key, el);
                  else itemRefs.current.delete(item.key);
                }}
                className={`nav-item${active === item.key ? " active" : ""}`}
                title={collapsed ? item.label : undefined}
                aria-current={active === item.key ? "page" : undefined}
                onClick={() => onNavigate(item.key)}
              >
                <Ico>{item.icon}</Ico>
                <span className="nav-label">{item.label}</span>
              </button>
            );
            const fnByKey = (key: Page) => kItems.find((it) => it.key === key)!;
            return (
              <>
                {renderItem(fnByKey("home"))}
                {kGroups.map((g) => (
                  <div className="nav-group" key={g.label}>
                    <div className="nav-group-label" aria-hidden={collapsed ? true : undefined}>
                      {collapsed ? "—" : g.label}
                    </div>
                    {g.keys.filter(allowed).map((k) => renderItem(fnByKey(k)))}
                  </div>
                ))}
              </>
            );
          })()}
        </div>
      </nav>

      <button
        className="side-toggle"
        onClick={onToggle}
        aria-label={collapsed ? "展开导航" : "折叠导航"}
        aria-expanded={!collapsed}
      >
        <svg
          className="chev"
          width="15"
          height="15"
          viewBox="0 0 16 16"
          fill="none"
          stroke="currentColor"
          strokeWidth="1.6"
          strokeLinecap="round"
          strokeLinejoin="round"
        >
          <path d="M10 3.5 5.5 8l4.5 4.5" />
        </svg>
        <span className="nav-label">折叠</span>
      </button>
    </aside>
  );
}
