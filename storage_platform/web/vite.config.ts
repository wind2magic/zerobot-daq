import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";
import {
  createAiLocalDispatchPlugin,
  isAiLocalDispatchConfigured,
} from "./ai-local-dispatch.mjs";

// Web UI 与 C++ 后端代码完全分离：开发/预览时把 API 请求代理到后端，
// 浏览器始终同源访问，避免跨域；生产部署由受控 Web 服务器承担同样的转发。
const kBackend =
  process.env.SP_API_ORIGIN || "http://127.0.0.1:18080";

const proxy = {
  "/v1": kBackend,
  "/health": kBackend,
};

// 本机 AI 派发只挂在 preview 上（不是 dev），且必须 SP_AI_DISPATCH_DIR 与
// SP_AI_DISPATCH_PROJECT_ID 同时显式设置；SP_AI_SYNTHETIC_PACKAGES_FILE 可选——
// 省略即不做包限制，配置后必须精确命中 {package_id, source_version,
// source_manifest_digest} pin，缺失/空/不安全一律 fail closed。
// 未启用时 plugins 与改动前完全一致。
const vPlugins = [react()];
if (isAiLocalDispatchConfigured(process.env)) {
  vPlugins.push(createAiLocalDispatchPlugin({ env: process.env }));
}

// 代码分割（P1-10）：
// - vendor-react：react/react-dom/scheduler 是体积最大且几乎不变的部分，单独成 chunk
//   后版本不变时浏览器可长期缓存，应用代码变更不会让它的缓存键失效；
// - 三个路由页由 App.tsx 的 React.lazy 按需拉取，rollup 自动为它们各出一个 chunk；
// - 入口 chunk 只剩应用外壳与列表/详情等首屏页面，受 check_bundle_budget.py 的
//   入口预算约束（scripts/check_bundle_budget.py，默认 300 KiB）。
const manualChunks = (id: string): string | undefined => {
  if (!id.includes("node_modules")) return undefined;
  // 只把运行时的核心归入 vendor-react；hash-wasm 等按需依赖留给 Rollup 自行决定，
  // 免得把只在传输页用到的模块提前拉进首屏。
  if (
    id.includes("/react/") ||
    id.includes("/react-dom/") ||
    id.includes("/scheduler/")
  ) {
    return "vendor-react";
  }
  return undefined;
};

export default defineConfig({
  plugins: vPlugins,
  // 上传首次使用哈希 Worker 时再发现依赖会触发整页重载，导致文件句柄和作业中断。
  optimizeDeps: { include: ["hash-wasm"] },
  build: {
    rollupOptions: {
      output: { manualChunks },
    },
  },
  server: {
    port: 5173,
    proxy,
  },
  preview: {
    port: 4173,
    proxy,
    // 预览实例用于评审：index.html 与带哈希的资源都禁止浏览器缓存，
    // 避免改版后仍加载旧 bundle（曾出现"新功能不生效"的假象）。
    headers: { "Cache-Control": "no-store" },
  },
});
