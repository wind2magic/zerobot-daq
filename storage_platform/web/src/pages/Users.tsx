/**
 * 用户与项目授权管理台。
 *
 * - 仅管理员可进入；非管理员整页替换为提示，不渲染成员列表。
 * - 停用、提权、撤销登录属于高风险动作，先经确认对话框，并在目标是当前账号时点名。
 * - 质量工作流的启用与补检各自复用一个幂等键：失败重试不重复下发命令，
 *   成功后才换新键（每批补检是独立命令）。
 * - 项目授权读取带 `AbortController`，切换选中用户即取消上一次请求。
 * - 更新用户只提交本次变动的字段；回传列表快照会在他并发改动后翻转角色。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import { ApiClient, describeApiError } from "../api/client";
import type { ManagedUser } from "../api/workflow";
import { kProjectActions, type ProjectAction } from "../auth/permissions";
import { useAuth } from "../auth/AuthProvider";
import { useConfirmAction } from "../components/ConfirmDialog";

// 管理台用更完整的中文名；键集必须与 kProjectActions 完全一致（Record 的
// 完整性检查 + test_permissions.mjs 的对账断言防漂移）。
export const kGrantLabels: Record<ProjectAction, string> = {
  "data.read": "数据查看",
  "data.manage": "数据管理",
  "data.convert": "数据转换",
  "annotation.edit": "事件标注",
  "quality.review": "质检审核",
  "training.deliver": "训练交付",
};

function initials(user: ManagedUser): string {
  const str = (user.display_name || user.username || "?").trim();
  return str.slice(0, 1).toUpperCase();
}

function closeMenu(evt: React.MouseEvent<HTMLElement>) {
  const elDetails = evt.currentTarget.closest("details");
  if (elDetails) {
    // 确认框关闭后应回到仍可见的菜单入口，而不是已折叠的菜单项。
    elDetails.querySelector("summary")?.focus();
    elDetails.removeAttribute("open");
  }
}

/**
 * 用户管理页。
 *
 * Props 要点：
 * - `api`：后端客户端；实例变化时复位忙态与动作代次。
 */
export function UsersPage({ api }: { api: ApiClient }) {
  const { session, refreshSession } = useAuth();
  const [arrUsers, setArrUsers] = useState<ManagedUser[]>([]);
  const [selected, setSelected] = useState<ManagedUser | null>(null);
  const [mapGrants, setMapGrants] = useState<Record<string, string[]>>({});
  const [bGrantsLoaded, setBGrantsLoaded] = useState(false);
  const [strCursor, setStrCursor] = useState<string | undefined>();
  const [strNextCursor, setStrNextCursor] = useState<string | null>(null);
  const [bCreateOpen, setBCreateOpen] = useState(false);
  const [strUsername, setStrUsername] = useState("");
  const [strPassword, setStrPassword] = useState("");
  const [strName, setStrName] = useState("");
  const [bAdmin, setBAdmin] = useState(false);
  const [strError, setStrError] = useState<string | null>(null);
  const [strNote, setStrNote] = useState<string | null>(null);
  const [bBusy, setBBusy] = useState(false);
  const nGeneration = useRef(0);
  const aliveRef = useRef(true);
  const apiRef = useRef(api);
  apiRef.current = api;
  const busyRef = useRef(false);
  const nActionRef = useRef(0);
  const { elConfirm, request: requestConfirm } = useConfirmAction();
  // 质量流程启用与历史补检的管理员入口。
  const [bQualityEnabled, setQualityEnabled] = useState<boolean | null>(null);
  const [bQualityBusy, setQualityBusy] = useState(false);
  const [strQualityNote, setStrQualityNote] = useState<string | null>(null);
  const refEnableKey = useRef<string | null>(null);
  const refBackfillKey = useRef<string | null>(null);

  useEffect(() => {
    let bAlive = true;
    if (!api.isAdmin) return () => { bAlive = false; };
    void api.qualityCapability().then((jsCapability) => {
      if (bAlive) setQualityEnabled(jsCapability.enabled);
    }).catch(() => {
      if (bAlive) setQualityEnabled(null);
    });
    return () => { bAlive = false; };
  }, [api]);

  const enableQualityFlow = async () => {
    const bConfirmed = await requestConfirm({
      strTitle: "启用质量工作流？",
      strMessage: <p>启用后旧审核请求必须携带轮次，未完成升级的全集群节点可能拒绝新命令。
        请确认所有 voter/learner 已升级到 cv=7，且短期内不计划降级。</p>,
      strConfirmLabel: "确认启用",
      strCancelLabel: "取消",
      bDanger: true,
    });
    if (!bConfirmed) return;
    setQualityBusy(true);
    setStrQualityNote(null);
    try {
      refEnableKey.current ??= crypto.randomUUID();
      const jsResult = await api.enableQuality(refEnableKey.current);
      refEnableKey.current = null;
      setQualityEnabled(jsResult.enabled);
      setStrQualityNote("质量工作流已启用。历史已提交标注可用「历史补检」分批接入。");
    } catch (err) {
      setStrQualityNote(`启用失败：${describeApiError(err)}`);
    } finally {
      setQualityBusy(false);
    }
  };

  const backfillQualityFlow = async () => {
    setQualityBusy(true);
    setStrQualityNote(null);
    try {
      refBackfillKey.current ??= crypto.randomUUID();
      const jsResult = await api.backfillQuality(refBackfillKey.current);
      // 一批成功后换新键：每批是新的服务端命令，继续点击才推进下一批。
      refBackfillKey.current = null;
      setStrQualityNote(`本批补检 ${jsResult.added} 条${jsResult.has_more ? "，仍有历史数据未补检。" : "，历史补检已完成。"}`);
    } catch (err) {
      setStrQualityNote(`补检失败：${describeApiError(err)}`);
    } finally {
      setQualityBusy(false);
    }
  };

  // 账号访问控制是高风险动作：执行前展示目标、后果与是否为自己，
  // 停用/提权/撤销登录不留在 ⋯ 菜单里一击生效。
  const fnConfirmUserAction = async (
    jsUser: ManagedUser,
    strAction: "disable" | "enable" | "grantAdmin" | "revokeAdmin" | "revokeSessions",
  ): Promise<boolean> => {
    const bSelf = jsUser.user_id === session?.user.id;
    const mapText: Record<typeof strAction, { title: string; message: string; label: string }> = {
      disable: {
        title: "停用该用户？",
        message: "停用后该用户无法登录，已有会话不会自动失效（可另外撤销登录）。",
        label: "停用用户",
      },
      enable: {
        title: "启用该用户？",
        message: "启用后该用户可以重新登录，并按已有项目授权访问数据。",
        label: "启用用户",
      },
      grantAdmin: {
        title: "设为管理员？",
        message: "管理员拥有全部项目权限，并可管理其他用户与启用质量流程。",
        label: "设为管理员",
      },
      revokeAdmin: {
        title: "取消管理员？",
        message: "取消后该用户只保留各项目显式授权的六项权限。系统不允许停用或降级最后一名可用管理员。",
        label: "取消管理员",
      },
      revokeSessions: {
        title: "撤销该用户的全部登录？",
        message: "该用户的所有浏览器会话立即失效，需要重新登录；未保存的页面草稿可能丢失。",
        label: "撤销登录",
      },
    };
    const jsText = mapText[strAction];
    return requestConfirm({
      strTitle: jsText.title,
      strMessage: <p>{jsText.message}{bSelf ? " 注意：这是你当前登录的账号。" : ""}</p>,
      strConfirmLabel: jsText.label,
      strCancelLabel: "取消",
      bDanger: strAction !== "enable",
      arrDetails: [
        { strLabel: "用户", strValue: `${jsUser.display_name || jsUser.username}（${jsUser.username}）` },
        { strLabel: "当前角色", strValue: jsUser.admin ? "管理员" : "成员" },
        { strLabel: "当前状态", strValue: jsUser.disabled ? "已停用" : "启用" },
      ],
    });
  };

  useEffect(() => {
    ++nActionRef.current;
    busyRef.current = false;
    setBBusy(false);
  }, [api]);

  const load = useCallback(async () => {
    const nCurrent = ++nGeneration.current;
    try {
      const jsPage = await api.listUsers(undefined, strCursor);
      if (nCurrent === nGeneration.current) {
        setArrUsers(jsPage.items);
        setStrNextCursor(jsPage.next_cursor ?? null);
      }
    } catch (err) {
      if (nCurrent === nGeneration.current) setStrError(describeApiError(err));
    }
  }, [api, strCursor]);

  useEffect(() => {
    aliveRef.current = true;
    void load();
    return () => {
      aliveRef.current = false;
      ++nGeneration.current;
    };
  }, [api, load, session?.current_project_id]);

  useEffect(() => {
    const controller = new AbortController();
    setMapGrants({});
    setBGrantsLoaded(false);
    if (selected) {
      void api.listUserProjects(selected.user_id, controller.signal)
        .then((jsPage) => {
          if (!controller.signal.aborted) {
            setMapGrants(Object.fromEntries(
              jsPage.items.map((jsItem) => [jsItem.project_id, jsItem.permissions]),
            ));
            setBGrantsLoaded(true);
          }
        })
        .catch((err) => {
          if (!controller.signal.aborted) setStrError(describeApiError(err));
        });
    }
    return () => controller.abort();
  }, [api, selected?.user_id]);

  async function act(fnAction: () => Promise<unknown>, strSuccess: string) {
    if (busyRef.current) return;
    const nAction = ++nActionRef.current;
    busyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      await fnAction();
      if (!aliveRef.current || apiRef.current !== api) return;
      setStrNote(strSuccess);
      await load();
      await refreshSession();
    } catch (err) {
      if (aliveRef.current && apiRef.current === api) setStrError(describeApiError(err));
    } finally {
      if (aliveRef.current && nAction === nActionRef.current) {
        busyRef.current = false;
        setBBusy(false);
      }
    }
  }

  if (!api.isAdmin) {
    return (
      <section className="card empty-state">
        <h1>没有用户管理权限</h1>
        <p className="muted">仅管理员可以管理成员与授权。</p>
      </section>
    );
  }

  return (
    <div className="page users-page">
      <header className="users-head">
        <div>
          <h1>用户</h1>
          <p className="lede">成员与项目权限。</p>
        </div>
        <button className={bCreateOpen ? "" : "primary"}
          onClick={() => setBCreateOpen((bOpen) => !bOpen)}>
          {bCreateOpen ? "收起" : "新建用户"}
        </button>
      </header>

      {strError && <p className="error" role="alert">{strError}</p>}
      {strNote && <p className="banner" role="status">{strNote}</p>}

      {bCreateOpen && (
        <section className="card user-create" aria-label="新建用户">
          <form onSubmit={(evt) => {
            evt.preventDefault();
            void act(async () => {
              await api.manageUser(null, {
                username: strUsername,
                password: strPassword,
                display_name: strName,
                admin: bAdmin,
              });
              if (!aliveRef.current || apiRef.current !== api) return;
              setStrPassword("");
              setStrUsername("");
              setStrName("");
              setBAdmin(false);
              setBCreateOpen(false);
            }, "用户已创建");
          }}>
            <label className="field">
              <span>用户名</span>
              <input required autoComplete="off" value={strUsername}
                onChange={(e) => setStrUsername(e.target.value)} />
            </label>
            <label className="field">
              <span>显示名称</span>
              <input value={strName} onChange={(e) => setStrName(e.target.value)} />
            </label>
            <label className="field">
              <span>初始密码</span>
              <input required type="password" autoComplete="new-password"
                value={strPassword} onChange={(e) => setStrPassword(e.target.value)} />
            </label>
            <label className="checkline">
              <input type="checkbox" checked={bAdmin}
                onChange={(e) => setBAdmin(e.target.checked)} />
              管理员
            </label>
            <div className="user-create-actions">
              <button className="primary" disabled={bBusy}>创建用户</button>
              <button type="button" onClick={() => setBCreateOpen(false)}>取消</button>
            </div>
          </form>
        </section>
      )}

      <section className="card" aria-label="质量流程管理">
        <div className="users-toolbar">
          <h2>质量工作流</h2>
          <span className={"state " + (bQualityEnabled ? "succeeded" : "queued")}>
            {bQualityEnabled === null ? "状态未知" : bQualityEnabled ? "已启用" : "未启用"}
          </span>
        </div>
        <p className="muted small">
          启用前确认所有节点已升级到 cv=7；启用后旧审核请求缺轮次会被拒绝，历史数据需要分批补检。
        </p>
        <div className="row">
          <button className="primary" disabled={bQualityBusy || bQualityEnabled === true}
            onClick={() => void enableQualityFlow()}>启用质量工作流</button>
          <button disabled={bQualityBusy || bQualityEnabled !== true}
            onClick={() => void backfillQualityFlow()}>
            {bQualityBusy ? "处理中…" : "历史补检一批"}
          </button>
        </div>
        {strQualityNote && <p className="muted" role="status">{strQualityNote}</p>}
      </section>

      <section className="card users-card">
        <div className="users-toolbar">
          <h2>成员</h2>
          <span className="muted small">{arrUsers.length} 人</span>
          <div className="users-pager">
            <button disabled={bBusy || !strCursor}
              onClick={() => setStrCursor(undefined)}>用户第一页</button>
            <button disabled={bBusy || !strNextCursor}
              onClick={() => setStrCursor(strNextCursor ?? undefined)}>下一页用户</button>
          </div>
        </div>

        <ul className="user-list">
          {arrUsers.length === 0 && <li className="user-empty muted">还没有成员。</li>}
          {arrUsers.map((jsUser) => {
            const bSelected = selected?.user_id === jsUser.user_id;
            return (
              <li key={jsUser.user_id} className={"user-row" + (bSelected ? " selected" : "")}>
                <span className="user-avatar" aria-hidden="true">{initials(jsUser)}</span>
                <div className="user-identity">
                  <strong>{jsUser.display_name || jsUser.username}</strong>
                  <span className="user-meta mono" title={jsUser.user_id}>
                    {jsUser.username} · {jsUser.user_id.slice(0, 8)}
                  </span>
                </div>
                <span className={"state " + (jsUser.admin ? "queued" : "")}>
                  {jsUser.admin ? "管理员" : "成员"}
                </span>
                <span className={"state " + (jsUser.disabled ? "failed" : "succeeded")}>
                  {jsUser.disabled ? "已停用" : "启用"}
                </span>
                <div className="user-actions">
                  <button onClick={() => {
                    setBGrantsLoaded(false);
                    setSelected(jsUser);
                  }}>项目授权</button>
                  <details className="row-menu">
                    <summary aria-label="更多操作">⋯</summary>
                    <div className="row-menu-panel">
                      <button disabled={bBusy} onClick={(evt) => {
                        closeMenu(evt);
                        void (async () => {
                          if (!await fnConfirmUserAction(jsUser, jsUser.disabled ? "enable" : "disable")) return;
                          // 只发送本次切换的字段：服务端 user-update 对缺省字段保留现值，
                          // 回传列表快照里的 admin 会在他人并发改动后意外翻转角色。
                          await act(() => api.manageUser(jsUser.user_id, {
                            disabled: !jsUser.disabled,
                          }), jsUser.disabled ? "用户已启用" : "用户已停用");
                        })();
                      }}>{jsUser.disabled ? "启用" : "停用"}</button>
                      <button disabled={bBusy} onClick={(evt) => {
                        closeMenu(evt);
                        void (async () => {
                          if (!await fnConfirmUserAction(jsUser, jsUser.admin ? "revokeAdmin" : "grantAdmin")) return;
                          await act(() => api.manageUser(jsUser.user_id, {
                            admin: !jsUser.admin,
                          }), jsUser.admin ? "已取消管理员" : "已设为管理员");
                        })();
                      }}>{jsUser.admin ? "取消管理员" : "设为管理员"}</button>
                      <button disabled={bBusy} onClick={(evt) => {
                        closeMenu(evt);
                        void (async () => {
                          if (!await fnConfirmUserAction(jsUser, "revokeSessions")) return;
                          await act(() => api.revokeUserSessions(jsUser.user_id), "已撤销该用户的登录");
                        })();
                      }}>撤销登录</button>
                    </div>
                  </details>
                </div>
              </li>
            );
          })}
        </ul>
      </section>

      {selected && (
        <section className="card grant-panel" aria-label={`${selected.username} 的项目授权`}>
          <div className="grant-head">
            <div>
              <h2>{selected.display_name || selected.username} 的项目授权</h2>
              <p className="muted small">
                {selected.admin ? "管理员默认拥有全部权限。" : "勾选项目权限后保存。"}
              </p>
            </div>
            <button onClick={() => setSelected(null)}>关闭</button>
          </div>
          {!bGrantsLoaded && <p className="muted small" role="status">正在读取…</p>}
          {session?.projects.map((jsProject) => {
            const arrCurrent = mapGrants[jsProject.project_id] ?? [];
            return (
              <div className="grant-project" key={jsProject.project_id}>
                <div className="grant-project-head">
                  <h3>{jsProject.name || jsProject.project_id}</h3>
                  <button disabled={bBusy || !bGrantsLoaded}
                    onClick={() => void act(
                      () => api.setUserPermissions(
                        selected.user_id, jsProject.project_id, arrCurrent,
                      ),
                      "项目权限已保存",
                    )}>保存此项目授权</button>
                </div>
                <div className="grant-perms">
                  {kProjectActions.map((strPermission) => (
                    <label className="perm" key={strPermission}>
                      <input type="checkbox"
                        disabled={bBusy || !bGrantsLoaded}
                        checked={arrCurrent.includes(strPermission)}
                        onChange={(e) => {
                          const arrNext = e.target.checked
                            ? [...new Set([...arrCurrent, strPermission, "data.read"])]
                            : strPermission === "data.read"
                              ? []
                              : arrCurrent.filter((strItem) => strItem !== strPermission);
                          setMapGrants({ ...mapGrants, [jsProject.project_id]: arrNext });
                        }} />
                      {kGrantLabels[strPermission]}
                    </label>
                  ))}
                </div>
              </div>
            );
          })}
        </section>
      )}


      {elConfirm}
    </div>
  );
}
