/**
 * 应用入口：把 `App` 挂到 `#root`。
 *
 * - `#root` 由 index.html 提供；缺失时类型断言不会兜住，挂载直接抛错。
 * - `StrictMode` 只在开发环境重复执行渲染与副作用，用于暴露不规范写法。
 */

import React from "react";
import ReactDOM from "react-dom/client";
import { App } from "./App";
import "./styles.css";

ReactDOM.createRoot(document.getElementById("root") as HTMLElement).render(
  <React.StrictMode>
    <App />
  </React.StrictMode>,
);
