/**
 * 顶栏项目切换器：切换当前项目，并展示项目内的权限摘要。
 *
 * 设计依据 docs/ui-username-password-auth-design.md §6.2。
 *
 * 约束：
 * - 项目列表只来自登录响应的会话；不提供手工输入项目 ID 的入口，避免把“知道 ID”
 *   当成“有权访问”。
 * - 切换包在 `runNavigationTransaction` 内：守卫检查与切换同一事务，未保存草稿要么
 *   保存成功、要么经用户确认后放弃；守卫拒绝时不发起切换。
 * - 导航过渡期间禁用入口；弹层的键盘行为与连接配置弹层一致，共用 usePopoverA11y。
 */

import { useRef, useState } from "react";
import { SpApiError } from "../api/client";
import { isNavigationTransition, runNavigationTransaction } from "../annotation/navGuard";
import { useNavGuardState } from "../annotation/useNavGuardState";
import { useAuth } from "../auth/AuthProvider";
import { kPermissionLabels, type ProjectAction } from "../auth/permissions";
import { usePopoverA11y } from "./usePopoverA11y";

/**
 * 渲染项目切换入口与弹层。
 *
 * Props：无；会话与 `selectProject` 取自 `useAuth()`。
 *
 * - `session` 为 null 时不渲染。
 * - 当前项目条目禁用，避免对同一项目重复发起切换。
 * - 会话缺少分级权限时显示“权限未分级（旧会话）”。
 */
export function ProjectSwitcher() {
  const { session, selectProject } = useAuth();
  const [open, setOpen] = useState(false);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const btnRef = useRef<HTMLButtonElement>(null);
  const panelRef = useRef<HTMLElement | null>(null);
  // 导航过渡期间禁用入口：守卫等待保存时不允许再次点击。
  const bNavBusy = useNavGuardState(isNavigationTransition);

  // 弹层键盘行为：打开时移焦、Escape 或外点关闭并归还焦点、Tab 在面板内循环。
  // 与连接配置弹层共用 usePopoverA11y，同类弹层保持一致；选择项目仍经过导航保护。
  usePopoverA11y({
    bOpen: open,
    refPanel: panelRef,
    refTrigger: btnRef,
    fnClose: () => setOpen(false),
    // 按钮与面板同处 .project-switcher 容器：点按钮不该被判为外部而先关后开。
    fnIgnoreOutside: (t) => t.closest(".project-switcher") !== null,
  });

  if (session === null) return null;
  const current = session.projects.find((p) => p.project_id === session.current_project_id);

  const onSelect = async (projectId: string) => {
    // 切换后编辑页的后续请求会落到另一个项目，因此走导航事务：守卫检查与切换同一事务，
    // 未保存草稿要么保存成功、要么由用户明确确认放弃；事务 await 动作完成后才解冻。
    setBusy(true);
    setError(null);
    const bRan = await runNavigationTransaction(async () => {
      try {
        await selectProject(projectId);
        setOpen(false);
      } catch (e: unknown) {
        setError(e instanceof SpApiError ? e.message : String(e));
      }
    });
    setBusy(false);
    if (!bRan) {
      return;  // 守卫拒绝：未发起切换
    }
  };

  return (
    <div className="project-switcher">
      <button ref={btnRef} aria-expanded={open} disabled={bNavBusy} onClick={() => setOpen((v) => !v)}>
        项目：{current?.name ?? "未选择"}
      </button>
      {open && (
        <section className="settings" aria-label="切换项目" ref={panelRef} role="dialog">
          <h2>切换项目</h2>
          {session.projects.length === 0 ? (
            <p className="muted">当前账号没有可访问的项目，请联系管理员授权。</p>
          ) : (
            <ul className="project-list">
              {session.projects.map((p) => (
                <li key={p.project_id}>
                  <button
                    disabled={busy || bNavBusy || p.project_id === session.current_project_id}
                    onClick={() => void onSelect(p.project_id)}
                  >
                    <span className="project-name">{p.name}</span>
                    <span className="muted">
                      {p.project_id}
                      {" · "}
                      {p.can_write ? "可写" : "只读"}
                      {p.permissions !== undefined
                        ? ` · ${p.permissions.length > 0
                            ? p.permissions.map((strItem) =>
                                kPermissionLabels[strItem as ProjectAction] ?? strItem).join(" / ")
                            : "无业务权限"}`
                        : " · 权限未分级（旧会话）"}
                    </span>
                  </button>
                </li>
              ))}
            </ul>
          )}
          {error && <p className="error">切换项目失败：{error}</p>}
        </section>
      )}
    </div>
  );
}
