/**
 * 项目选择器（docs/ui-username-password-auth-design.md §6.2）。
 *
 * - 只列出登录响应里下发的项目；列表为空时提示联系管理员授权。
 * - 不接受手工输入项目 ID：把"知道 ID"当成"有权访问"会绕过服务端授权模型（§11）。
 * - 选择结果写回服务端会话，后续请求按该会话的项目归属重新授权。
 */

import { useState } from "react";
import { SpApiError } from "../api/client";
import { useAuth } from "../auth/AuthProvider";

/**
 * 渲染当前账号可访问的项目，并提交项目切换。
 *
 * Props 要点：
 * - 无 props：会话与切换动作取自 useAuth。
 * - session 为 null 时不渲染任何内容。
 * - 提交期间禁用全部按钮；失败展示 SpApiError.message，其余转成字符串。
 */

export function ProjectPicker() {
  const { session, selectProject } = useAuth();
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  if (session === null) return null;
  const projects = session.projects;
  if (projects.length === 0) {
    return (
      <section className="card picker-card">
        <h2>尚未授权任何项目</h2>
        <p className="muted">当前账号没有可访问的项目，请联系管理员为该账号授权。</p>
      </section>
    );
  }
  const onSelect = async (projectId: string) => {
    setBusy(true);
    setError(null);
    try {
      await selectProject(projectId);
    } catch (e) {
      setError(e instanceof SpApiError ? e.message : String(e));
    } finally {
      setBusy(false);
    }
  };
  return (
    <section className="card picker-card">
      <h2>选择项目</h2>
      <p className="muted">请选择本次要操作的项目。项目权限由服务端每次校验。</p>
      <ul className="project-list">
        {projects.map((p) => (
          <li key={p.project_id}>
            <button
              disabled={busy}
              onClick={() => void onSelect(p.project_id)}
            >
              <span className="project-name">{p.name}</span>
              <span className="muted">
                {p.project_id}
                {" · "}
                {p.can_write ? "可写" : "只读"}
              </span>
            </button>
          </li>
        ))}
      </ul>
      {error && <p className="error">切换项目失败：{error}</p>}
    </section>
  );
}
