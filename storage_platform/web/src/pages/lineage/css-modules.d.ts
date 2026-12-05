/**
 * 本目录的 CSS Module 环境声明。
 *
 * Vite 对 `*.module.css` 返回类名映射；仓库没有全局的 vite/client 类型，
 * 这里用最小模块声明让 `import styles from "./lineage.module.css"` 通过类型检查。
 * 保持文件无顶层 import/export，使声明处于全局作用域。
 */
declare module "*.module.css" {
  const classes: Record<string, string>;
  export default classes;
}
