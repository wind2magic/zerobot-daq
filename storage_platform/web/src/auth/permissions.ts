/**
 * 业务动作到项目权限的映射。
 *
 * - 侧栏、首页入口、页面深链与按钮共用本表，同一能力不在各处另写判据。
 * - 服务端仍逐请求复核授权，这里只决定界面是否给出入口。
 */
export type ProjectAction =
  | "data.read"
  | "data.manage"
  | "data.convert"
  | "annotation.edit"
  | "quality.review"
  | "training.deliver";

// 动作全集的声明顺序：权限勾选 UI 与标签映射都从这里取键。新增动作时
// Record<ProjectAction, …> 的完整性检查会迫使所有消费方补齐。
export const kProjectActions: ProjectAction[] = [
  "data.read",
  "data.manage",
  "data.convert",
  "annotation.edit",
  "quality.review",
  "training.deliver",
];

export interface PermissionProbe {
  isAdmin: boolean;
  hasPermission(strPermission: string): boolean;
}

export const kPermissionLabels: Record<ProjectAction, string> = {
  "data.read": "查看",
  "data.manage": "管理",
  "data.convert": "转换",
  "annotation.edit": "标注",
  "quality.review": "审核",
  "training.deliver": "训练交付",
};

/**
 * 判断当前账号能否执行某个项目动作。
 *
 * @param api 权限探针：管理员标记 + 单权限查询。
 * @param strAction 业务动作，取值见 ProjectAction。
 * @returns 管理员恒为 true，其余按 hasPermission 结果。
 */
export function canDo(api: PermissionProbe, strAction: ProjectAction): boolean {
  return api.isAdmin || api.hasPermission(strAction);
}
