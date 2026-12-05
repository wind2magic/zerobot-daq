/** 主动学习共享传输类型，详见 docs/active-learning-workflow-contract.md。 */
export interface ActiveLearningCapability {
  enabled: boolean;
  feedback_inspection_enabled: boolean;
  inspection_policy?: string;
}

export type ActiveLearningCollection = "feedback" | "inventories" | "plans";

export interface ActiveLearningPageResult<T> {
  items: T[];
  next_cursor: string | null;
}

export interface ActiveLearningArtifact {
  package_id: string;
  version: number;
  manifest_digest: string;
  path: string;
  sha256: string;
}
