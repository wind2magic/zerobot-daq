/**
 * 转换任务契约类型。
 *
 * - 字段名与服务端 taskJson 一致；改名会让界面静默显示成 "-"。
 * - progress 是 0–100 的整数百分比，分段含义见 pages/Conversions.tsx。
 * - 可选字段表示该状态下服务端可能不返回，展示层按缺省处理。
 */

export interface ConversionTask {
  task_id: string;
  project_id?: string;
  source_package_id?: string;
  source_version?: number;
  converter?: string;
  converter_version?: string;
  parameters?: unknown;
  state: string;
  progress?: number;
  attempts?: number;
  worker_id?: string | null;
  cancel_requested?: boolean;
  result_package_id?: string | null;
  result_version?: number | null;
  error?: string | null;
  created_at?: string;
  started_at?: string | null;
  completed_at?: string | null;
}

export interface ConversionPage {
  items: ConversionTask[];
  next_cursor: string | null;
}

