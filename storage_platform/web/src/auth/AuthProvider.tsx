/**
 * 认证状态提供者：会话恢复、登录登出与项目切换。
 *
 * 设计依据 docs/ui-username-password-auth-design.md §6.2。
 *
 * 职责：
 * - 启动时经 GET /v1/auth/session 恢复会话，并提供登录、登出、当前项目切换。
 * - 广播 401，业务请求据此统一清理状态并回登录页，且不重放写请求。
 *
 * 会话隔离：
 * - 客户端身份与代际：回调在创建时固化 `(AuthClient 实例, 认证代际)`，执行前任一不符即
 *   视为失效，不更新状态也不清会话。业务 ApiClient 的归属由 endpoint 标识，回调可携带
 *   该标识进一步校验（见 client.ts）。
 * - 读不覆写：refreshSession 不覆盖 login / logout / selectProject。写入经变更队列串行；
 *   读取在变更在途时等待，且只在发起 GET 到返回之间无变更落地时才应用结果。CSRF 恢复
 *   走独立读取路径，与变更队列不互锁。
 * - 代际递增即作废此前在途请求与旧回调；时机为端点变化、登录或身份更换、退出成功、401、
 *   刷新观察到 null 或不同用户。
 */

import {
  createContext,
  useCallback,
  useContext,
  useEffect,
  useMemo,
  useRef,
  useState,
  type ReactNode,
} from "react";
import { AuthClient } from "./client";
import type { AuthSession, LoginResponse } from "./types";

interface AuthContextValue {
  session: AuthSession | null;
  ready: boolean; // 启动恢复是否完成（未完成时不要闪登录页）
  login: (username: string, password: string) => Promise<void>;
  logout: () => Promise<void>;
  selectProject: (projectId: string) => Promise<void>;
  // 业务客户端使用：Cookie 会话的写请求需要当前 CSRF。
  csrfToken: string;
  // 403 csrf_failed 时刷新会话中的 CSRF；原请求由调用方决定是否重试。
  // 可选 clientId：业务 ApiClient 的归属标识（endpoint），供身份校验。
  refreshSession: (clientId?: string) => Promise<void>;
  onUnauthorized: (clientId?: string) => void;
}

const AuthContext = createContext<AuthContextValue | null>(null);

/**
 * 读取认证上下文。
 *
 * @returns 当前会话、CSRF 与四个认证动作。
 * @throws Error 在 AuthProvider 之外调用时抛出。
 */
export function useAuth(): AuthContextValue {
  const value = useContext(AuthContext);
  if (value === null) throw new Error("useAuth 必须在 AuthProvider 内使用");
  return value;
}

// 变更队列上下文：变更在入队时固化代际 / 客户端与入队序号；执行返回后由
// invalid() 判定该变更是否已被更晚的变更取代（取代则丢弃结果，保持返回 void）。
interface MutationCtx {
  invalid: () => boolean;
}

/**
 * 为子树提供认证上下文。
 *
 * Props 要点：
 * - `endpoint`：端点标识；变化会重建 AuthClient 并开启新代际。
 * - `children`：需要使用 useAuth 的子树。
 *
 * - 启动恢复未完成时 `ready` 为 false，调用方据此避免闪一下登录页。
 */
export function AuthProvider({
  endpoint,
  children,
}: {
  endpoint: string;
  children: ReactNode;
}) {
  const [session, setSession] = useState<AuthSession | null>(null);
  const [ready, setReady] = useState(false);
  const client = useMemo(() => new AuthClient(endpoint), [endpoint]);

  // 会话最新值（避免异步回调读到闭包里的旧 state）。
  const sessionRef = useRef<AuthSession | null>(session);
  sessionRef.current = session;
  // 当前客户端实例：端点变化即换新实例，旧实例的迟到回调据此作废。
  const clientRef = useRef(client);
  clientRef.current = client;

  // 认证代际（state 驱动回调重建；ref 供异步路径即时比对）。
  const authGenRef = useRef(0);
  const [authGen, setAuthGen] = useState(0);
  const bumpGen = useCallback(() => {
    authGenRef.current += 1;
    setAuthGen(authGenRef.current);
  }, []);

  // 变更队列：login/logout/selectProject 之间互斥。
  const mutationTailRef = useRef<Promise<void>>(Promise.resolve());
  // 入队序号：每次变更入队 +1；执行完发现不再是"最新入队者"则丢弃结果。
  const enqueueSeqRef = useRef(0);
  // 变更落地序号：任一变更返回（无论是否生效）+1。刷新据此判断"发起后是否已有变更落地"。
  const mutationSeqRef = useRef(0);
  // 在途变更的完成信号；刷新在变更在途时等待它（合并为变更后的一次刷新）。
  const activeMutationRef = useRef<Promise<void> | null>(null);

  useEffect(() => {
    let alive = true;
    setReady(false);
    // 端点/客户端变化即开启新代际：旧端点在途的响应一律作废。
    const nGen = ++authGenRef.current;
    setAuthGen(nGen);
    const thisClient = client;
    const restore = async () => {
      try {
        const next = await thisClient.loadSession();
        if (alive && nGen === authGenRef.current && thisClient === clientRef.current) {
          sessionRef.current = next;
          setSession(next);
        }
      } catch {
        if (alive && nGen === authGenRef.current && thisClient === clientRef.current) {
          sessionRef.current = null;
          setSession(null);
        }
      } finally {
        if (alive) setReady(true);
      }
    };
    void restore();
    return () => {
      alive = false;
    };
  }, [client]);

  // 变更串行入口：fn 在队列中执行；执行前登记在途信号，返回后递增落地序号。
  const runMutation = useCallback(
    (fn: (ctx: MutationCtx) => Promise<void>): Promise<void> => {
      const nSeq = ++enqueueSeqRef.current;
      const nGen = authGenRef.current;
      const thisClient = clientRef.current;
      const run = mutationTailRef.current.then(async () => {
        let fnSettle: () => void = () => {};
        const done = new Promise<void>((resolve) => {
          fnSettle = resolve;
        });
        activeMutationRef.current = done;
        try {
          await fn({
            invalid: () =>
              nSeq !== enqueueSeqRef.current ||
              nGen !== authGenRef.current ||
              thisClient !== clientRef.current,
          });
        } finally {
          mutationSeqRef.current += 1;
          fnSettle();
          if (activeMutationRef.current === done) activeMutationRef.current = null;
        }
      });
      mutationTailRef.current = run.then(
        () => undefined,
        () => undefined,
      );
      return run;
    },
    [],
  );

  const login = useCallback(
    async (username: string, password: string) => {
      await runMutation(async (ctx) => {
        const res: LoginResponse = await client.login(username, password);
        if (ctx.invalid()) return; // 已被更晚的变更取代 / 会话已更换
        sessionRef.current = res;
        setSession(res);
        // 登录身份更换：递增代际，作废旧登录态在途请求与本轮之前的 onUnauthorized。
        bumpGen();
      });
    },
    [client, runMutation, bumpGen],
  );

  const logout = useCallback(async () => {
    await runMutation(async (ctx) => {
      const csrf = sessionRef.current?.csrf_token ?? "";
      // 服务端登出失败时不清空本地状态：Cookie 仍有效，清空只会让界面假装已退出，
      // 刷新后又“恢复登录”。失败抛给调用方，由界面提示并可重试。
      await client.logout(csrf);
      if (ctx.invalid()) return; // 会话已更换 / 已被更晚的变更取代
      sessionRef.current = null;
      setSession(null);
      // 退出成功：递增代际，作废旧登录态的一切在途响应。
      bumpGen();
    });
  }, [client, runMutation, bumpGen]);

  const selectProject = useCallback(
    async (projectId: string) => {
      await runMutation(async (ctx) => {
        const cur = sessionRef.current;
        if (cur === null) throw new Error("未登录");
        const res = await client.selectProject(projectId, cur.csrf_token);
        if (ctx.invalid()) return; // 已被更晚的变更取代 / 会话已更换
        // POST /v1/auth/project 只返回项目摘要（current_project_id / projects / csrf），
        // 不含 user（§4.3）；整体替换会让 session.user 丢失、界面随后读到 undefined。
        // 因此把响应的项目字段合进已有会话并保留 user；同用户不递增代际，编辑会话不重置。
        const merged: AuthSession = {
          ...cur,
          projects: res.projects ?? cur.projects,
          current_project_id: res.current_project_id,
          csrf_token: res.csrf_token ?? cur.csrf_token,
        };
        sessionRef.current = merged;
        setSession(merged);
      });
    },
    [client, runMutation],
  );

  // 认证读取：仅在"发起 GET 到返回之间无变更落地、无在途变更、客户端与代际未变"时
  // 应用结果，避免旧 GET 覆盖更晚的变更成功。（CSRF 恢复走此独立路径，与变更队列
  // 不形成互锁：变更不等待刷新。）
  const refreshSession = useCallback(
    async (optClientId?: string) => {
      const nGen = authGen; // 回调创建时的代际（state）
      const thisClient = client; // 回调创建时的客户端身份
      const isStale = () =>
        nGen !== authGenRef.current ||
        thisClient !== clientRef.current ||
        (optClientId !== undefined && optClientId !== endpoint);
      if (isStale()) return; // 旧客户端/旧代际的迟到回调：不发起有效刷新
      // 变更在途：合并为"变更完成后的一次刷新"。
      const active = activeMutationRef.current;
      if (active) await active;
      if (isStale()) return;
      const nMut = mutationSeqRef.current;
      const next = await thisClient.loadSession();
      if (isStale()) return;
      if (nMut !== mutationSeqRef.current || activeMutationRef.current !== null) {
        return; // 期间有变更落地：旧的读取结果不得覆盖新状态
      }
      if (next === null) {
        sessionRef.current = null;
        setSession(null);
        // 会话失效：递增代际，作废旧请求与旧回调。
        bumpGen();
        return;
      }
      const bChangedUser =
        sessionRef.current === null || sessionRef.current.user.id !== next.user.id;
      sessionRef.current = next;
      setSession(next);
      // 认证边界（换用户）才递增代际并让 App 的资源页因 sessionKey 变化重挂载；
      // 同用户仅 CSRF 轮换：应用新 token 但不重置编辑会话（user/项目不变）。
      if (bChangedUser) bumpGen();
    },
    [authGen, client, endpoint, bumpGen],
  );

  const onUnauthorized = useCallback(
    (optClientId?: string) => {
      // 绑定回调所属会话：创建时的代际/客户端若已被更新覆盖，迟到的 401 一律忽略。
      if (authGen !== authGenRef.current || client !== clientRef.current) return;
      if (optClientId !== undefined && optClientId !== endpoint) return;
      sessionRef.current = null;
      setSession(null);
      // 会话失效：递增代际，作废此前一切在途请求与回调。
      bumpGen();
    },
    [authGen, client, endpoint, bumpGen],
  );

  const value = useMemo<AuthContextValue>(
    () => ({
      session,
      ready,
      login,
      logout,
      selectProject,
      csrfToken: session?.csrf_token ?? "",
      refreshSession,
      onUnauthorized,
    }),
    [session, ready, login, logout, selectProject, refreshSession, onUnauthorized],
  );

  return <AuthContext.Provider value={value}>{children}</AuthContext.Provider>;
}
