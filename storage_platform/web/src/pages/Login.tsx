/**
 * 登录页：用户名加密码登录，并提供未登录状态下的服务端点设置。
 *
 * 约束：
 * - 登录失败统一提示，不区分账号不存在与密码错误；密码不回显，不进入 URL、DOM 文本或日志。
 * - 端点设置必须在未登录状态可达：缓存端点失效（换机、改端口、反代迁移）时仍能修正，
 *   否则会陷入“登录失败且无处改配置”的死循环。
 * - 端点保存与设置面板走同一落盘路径；存储写入失败时显示可操作错误，不声称成功，
 *   也不切换端点（§8.3）。
 * - 版面整屏两栏：左侧品牌与说明，右侧登录表单；窄屏折成上下两段，断点见 login.css。
 */

import { useState, type FormEvent } from "react";
import { SpApiError } from "../api/client";
import { saveEndpoint } from "../state/settings";
import { applyEndpointSave } from "../annotation/model";
import { useAuth } from "../auth/AuthProvider";
import { BrandMark } from "../components/BrandMark";

/**
 * 渲染登录表单与端点设置入口。
 *
 * Props 要点：
 * - `endpoint`：当前端点，作为输入框初值。
 * - `onEndpointChange`：端点保存成功后通知外层重建客户端。
 *
 * - 登录失败提示挂在密码框上并标 `aria-invalid`，读屏重新聚焦时能听到原因。
 * - 端点输入改动即撤销旧的成功提示。
 */
export function LoginPage({
  endpoint,
  onEndpointChange,
}: {
  endpoint: string;
  onEndpointChange: (next: string) => void;
}) {
  const { login } = useAuth();
  const [username, setUsername] = useState("");
  const [password, setPassword] = useState("");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [endpointDraft, setEndpointDraft] = useState(endpoint);
  const [endpointError, setEndpointError] = useState<string | null>(null);
  // 保存成功也要给反馈：静默成功时用户无法确认端点是否已经生效。
  const [strEndpointOk, setStrEndpointOk] = useState<string | null>(null);
  const [showEndpoint, setShowEndpoint] = useState(false);

  const onSubmit = async (e: FormEvent) => {
    e.preventDefault();
    if (busy) return;
    setBusy(true);
    setError(null);
    try {
      await login(username.trim(), password);
      // 成功后 AuthProvider 更新会话，App 切换到主界面。
    } catch (e2) {
      // 统一提示：服务端对不同失败原因返回同一 code 与消息，这里直接展示。
      setError(e2 instanceof SpApiError ? e2.message : String(e2));
    } finally {
      setBusy(false);
    }
  };

  return (
    <div className="login-scene">
      <div className="login-card">
        <aside className="login-brand">
          <div className="login-mast">
            <span className="login-mark">
              <BrandMark size={38} />
            </span>
            <span className="login-wordmark">采集数据存储平台</span>
          </div>

          <div className="login-pitch">
            <p className="login-statement">
              把每一次采集，
              <br />
              变成可交付的版本。
            </p>
          </div>
        </aside>

        <section className="login-sheet" aria-labelledby="login-title">
          <form className="login-form" onSubmit={(e) => void onSubmit(e)}>
            <div className="login-form-head">
              <h1 id="login-title">登录</h1>
              <p className="muted">使用平台账号进入工作台。</p>
            </div>

            <label>
              用户名
              <input
                autoComplete="username"
                autoFocus
                value={username}
                onChange={(e) => setUsername(e.target.value)}
              />
            </label>
            <label>
              密码
              <input
                type="password"
                autoComplete="current-password"
                value={password}
                onChange={(e) => setPassword(e.target.value)}
                // 登录失败是凭据错误：把提示挂到密码框上，并用 aria-invalid 标出不合法，
                // 读屏用户重新聚焦时就能听到原因（role="alert" 只管插入当刻的播报）。
                aria-invalid={error !== null}
                aria-describedby={error !== null ? "login-error" : undefined}
              />
            </label>
            {error && (
              <p className="error" id="login-error" role="alert">
                登录失败：{error}
              </p>
            )}
            <button className="primary" type="submit" disabled={busy || !username || !password}>
              {busy && <span className="spinner" aria-hidden="true" />}
              {busy ? "登录中…" : "登录"}
            </button>

            <div className="endpoint-box">
              <button
                type="button"
                className="link"
                aria-expanded={showEndpoint}
                onClick={() => setShowEndpoint((v) => !v)}
              >
                服务端点设置…
              </button>
              {showEndpoint && (
                <>
                  <label>
                    API 端点（留空 = 同源，经 Web 服务器/开发代理转发）
                    <input
                      value={endpointDraft}
                      placeholder="https://storage.internal 或留空"
                      onChange={(e) => {
                        setEndpointDraft(e.target.value);
                        setStrEndpointOk(null); // 改动即撤销旧的成功提示（不能替新值背书）
                      }}
                      aria-invalid={endpointError !== null}
                      aria-describedby={endpointError !== null ? "endpoint-error" : undefined}
                    />
                  </label>
                  <div className="row">
                    <button
                      type="button"
                      onClick={() => {
                        // - 与设置面板同一落盘路径：只调 onEndpointChange 会让端点刷新后
                        //   丢失（loadEndpoint 读 sessionStorage），回到失效端点。
                        // - 存储写入可能抛错（隐私模式 / 配额 / 被禁用）：显示可操作错误，
                        //   不得在保存失败时声称成功，此时也不切换端点（§8.3）。
                        const strNext = endpointDraft.trim();
                        const res = applyEndpointSave(strNext, saveEndpoint);
                        if (!res.bOk) {
                          setEndpointError(res.error ?? "端点未能保存。");
                          setStrEndpointOk(null);
                          return;
                        }
                        onEndpointChange(strNext);
                        setEndpointError(null);
                        setStrEndpointOk("端点已保存并生效。");
                      }}
                    >
                      应用端点
                    </button>
                  </div>
                  {endpointError !== null && (
                    <p className="error" id="endpoint-error" role="alert">
                      端点未保存：{endpointError}
                    </p>
                  )}
                  {endpointError === null && strEndpointOk !== null && (
                    <p className="muted" role="status">{strEndpointOk}</p>
                  )}
                </>
              )}
            </div>
          </form>

          <p className="login-foot">会话由服务端签发的 HttpOnly Cookie 维持；退出登录即吊销。</p>
        </section>
      </div>
    </div>
  );
}
