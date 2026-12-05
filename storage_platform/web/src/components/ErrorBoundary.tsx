/**
 * 页面级渲染错误边界。
 *
 * - 单个视图渲染抛错时用错误卡片替代，其余页面继续可用。
 * - 只捕获渲染期错误；事件处理器与异步回调里的异常仍由调用方处理。
 * - 典型触发源是历史 QC/标注包缺少当前版本所需字段，这类数据无法在运行期穷举校验。
 * - `resetKey` 变化时清除错误态，切换/返回页面即可恢复，无需整页刷新。
 */

import { Component, type ErrorInfo, type ReactNode } from "react";

interface Props {
  children: ReactNode;
  // 页面标识变化时自动清除错误态：出错后切换/返回页面即可恢复，无需整页刷新。
  resetKey: string;
}

interface State {
  error: Error | null;
}

/**
 * 包裹单个页面视图的错误边界。
 *
 * Props 要点：
 * - `resetKey`：页面标识；变化时清除错误态。
 */
export class ErrorBoundary extends Component<Props, State> {
  state: State = { error: null };

  static getDerivedStateFromError(error: Error): State {
    return { error };
  }

  componentDidCatch(error: Error, info: ErrorInfo) {
    // 控制台留痕便于排查；不向用户暴露堆栈。
    console.error("页面渲染失败：", error, info.componentStack);
  }

  componentDidUpdate(prev: Props) {
    if (this.state.error !== null && prev.resetKey !== this.props.resetKey) {
      this.setState({ error: null });
    }
  }

  render() {
    if (this.state.error !== null) {
      return (
        <section className="card" role="alert">
          <h2>页面渲染失败</h2>
          <p className="muted">
            该视图在渲染时出错，可能是历史数据缺少当前版本所需的字段。其余功能不受影响，
            可切换到其它页面，或重试。
          </p>
          <p className="mono small">{this.state.error.message}</p>
          <div className="row">
            <button
              className="primary"
              onClick={() => this.setState({ error: null })}
            >
              重试
            </button>
            <button onClick={() => { window.location.hash = "/packages"; }}>
              返回数据包列表
            </button>
            <button onClick={() => window.location.reload()}>
              重新加载页面
            </button>
          </div>
          <p className="muted small">
            重试只重新渲染当前视图；若同一份历史数据持续触发错误，请返回列表或刷新页面。
            工作台渲染异常会卸载编辑页，离开前请先复制需要保留的内容。
          </p>
        </section>
      );
    }
    return this.props.children;
  }
}
