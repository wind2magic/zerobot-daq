/**
 * 上传记录契约类型（GET /v1/uploads）。
 *
 * - 服务端是数据的唯一来源：会话记录持久化在状态机里，COMPLETE 会话不会过期。
 * - 浏览器不把已完成作业留在内存或 localStorage，刷新、换标签页后一律重新拉取。
 * - 归属数据包后，上传侧只能查看，不能删除或复用。
 */

export interface UploadSummary {
  upload_id: string;
  blob_id: string;
  /** 客户端创建会话时提供的展示文件名；加字段前创建的旧记录为空串。 */
  filename: string;
  size: number;
  sha256: string;
  /** 状态机取值：OPEN / ASSEMBLING / COMPLETE / EXPIRED。 */
  state: string;
  /** 创建时刻（RFC3339）；旧记录为空串。 */
  created_at: string;
  /** 完成时刻（RFC3339）；旧记录为空串。 */
  completed_at: string;
  /** completed_at - created_at（秒）；任一时间缺失为 null。 */
  duration_seconds: number | null;
  /** 上传者身份（展示用）：用户 ID / 旧令牌指纹；旧记录为空串。 */
  uploaded_by_id: string;
  uploaded_by_name: string;
  /** 已并入的数据包；未归属为 null。归属后上传侧只能查看，不能删除/复用。 */
  package_id: string | null;
  package_version: number | null;
  expires_at: string;
}

export interface UploadPage {
  items: UploadSummary[];
  next_cursor: string | null;
}
