/** 采集任务管理共享传输类型，详见 docs/collection-task-management-design.md §7。 */
export interface CollectionTaskCapability {
  /** 采集任务主能力（任务/执行单/登记）。 */
  enabled: boolean;
  /**
   * 离线交接与回流能力；独立于 `enabled`。
   *
   * 只有显式为 `true` 才展示交接入口；请求成功但没有该字段时不能猜测可用。
   */
  handover_enabled?: boolean;
  /**
   * 不可变修订能力（Phase 2A）；独立于 `enabled`。
   *
   * 只有显式为 `true` 才展示修订条、历史只读视图与草稿动作。
   */
  revisions_enabled?: boolean;
  /**
   * 执行单替换/取消生命周期（Phase 2B）；独立于 `enabled`。
   *
   * 只有显式为 `true` 才展示执行单替换、取消请求与取消确认入口。
   */
  order_lifecycle_enabled?: boolean;
  /** 采集任务选择主动学习计划来源；独立于 `enabled`，只认显式 `true`。 */
  plan_source_enabled?: boolean;
  /** 结项闭包的计划反馈模板/回执/提交；独立于 `enabled`，只认显式 `true`。 */
  plan_feedback_enabled?: boolean;
  /** 归属差异审计列表/记录；独立于 `enabled`，只认显式 `true`。 */
  attribution_enabled?: boolean;
  /** 归属 resolve/credit 是否开放；只有显式 `true` 才出现 resolve 入口，否则保持审计流。 */
  attribution_resolve_enabled?: boolean;
  /**
   * 回执 item 的 resolve 是否开放；与通用 resolve 分开增量门控。
   *
   * 旧服务没有该键时必须保持原有 hold/no_credit 审计流，不能借用
   * `attribution_resolve_enabled` 推断回执能力。
   */
  attribution_receipt_resolve_enabled?: boolean;
}

export interface CollectionTaskPageResult<T> {
  items: T[];
  next_cursor: string | null;
}

export interface CollectionArtifact {
  package_id: string;
  version: number;
  manifest_digest: string;
  path: string;
  sha256: string;
}
