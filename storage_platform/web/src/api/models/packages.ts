/**
 * 数据包、清单与版本契约类型。
 *
 * - 字段名与服务端 JSON 一致，改名会让界面静默显示成 "-"。
 * - 可选字段表示服务端可能不返回，展示层按缺省处理。
 */

export interface PackageSummary {
  package_id: string;
  /** 清单 metadata.name（可选；旧包为空串）。 */
  name?: string | null;
  /** 命中版本的清单条目数。 */
  entry_count?: number;
  /** raw = 上传文件组装的原始数据集；derived = 转换产出的数据集。缺省按 raw。 */
  kind?: "raw" | "derived";
  source_package_id?: string | null;
  source_version?: number | null;
  version: number;
  latest_version: number;
  device?: string | null;
  task?: string | null;
  captured_at?: string | null;
  tags: Record<string, string>;
  published_at?: string | null;
}

export interface PackagePage {
  items: PackageSummary[];
  next_cursor: string | null;
  /** 仅 include_total=1 且首页/无过滤条件时返回项目级包总数；其余为 null。 */
  total?: number | null;
}

export interface ManifestEntry {
  path: string;
  role: string;
  blob_id: string;
  size?: number;
  sha256?: string;
}

export interface Manifest {
  metadata: {
    device?: string | null;
    task?: string | null;
    captured_at?: string | null;
    tags?: Record<string, string>;
  };
  entries: ManifestEntry[];
}

export interface VersionInfo {
  package_id: string;
  version: number;
  state: string;
  expected_parent_version: number;
  latest_version: number;
  note?: string;
  source?: { package_id: string; version: number } | null;
  created_at?: string;
  published_at?: string | null;
  manifest_digest?: string | null;
  manifest?: Manifest | null;
}

// 版本列表项：不含 manifest（列表只给摘要，manifest 按版本单独取）。
export interface VersionSummary {
  package_id: string;
  version: number;
  state: string;
  expected_parent_version: number;
  latest_version: number;
  note?: string;
  source?: { package_id: string; version: number } | null;
  created_at?: string;
  published_at?: string | null;
  manifest_digest?: string | null;
}

export interface VersionPage {
  items: VersionSummary[];
  next_cursor: string | null;
  latest_version: number;
}

// 转换任务字段按服务端 taskJson 显式声明（设计文档 SP-CLIENT-ARCH-001 §4.2）。
// 用 Record<string, unknown> 透传时，服务端改字段名只会让界面静默显示成 "-"。
