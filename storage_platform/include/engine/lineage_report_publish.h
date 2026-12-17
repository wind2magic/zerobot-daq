#pragma once

/**
 * @file lineage_report_publish.h
 * @brief PUBLISH 的纯规划层：从已读状态构造 checked RawWrite 集，不写文件、不落盘。
 *
 * 未来 versioned authenticated apply 在单线程 apply 内调用本层。输入是 STAGE 已落盘的
 * 精确身份与块 hold、调用方对副本文件字节的显式证明、以及 v2 回执头；输出是同一批写入：
 * COMMITTED 对象记录、最终 `object/<blob>/chunk/<index>` hold（同键覆盖 STAGE hold）、
 * 可选 `chunkref/` 反向索引、v2 receipt、HELD typed owner、`reports+1` 配额、
 * staging 计数/字节释放、删除 stage 行，以及可选的 checked 幂等回执。
 *
 * 本层只读 MetaState，不调用 applyBatch，不创建/写入副本文件，不分配 stage/chunk 代际。
 *
 * ## 显式调用方证明（必须由 apply 上游提供）
 *
 * 本层不读取任何副本文件，因此**不能**自行证明 `chunk_id = sha256(文件字节)`。调用方必须
 * 在 `PublishFileEvidence::m_vDurablyVerifiedReplicas` 中显式声明：列出的副本在 stage 记录的
 * 精确预约代际上已持久化并被逐字节核验，内容摘要为 `m_block.m_strChunkId`。这份证明至少要
 * 覆盖现有 durable quorum（`min(kMinDurableReplicas, target_count)`），不要求“全部冻结目标
 * 副本都新建成功”作为普通发布的 durability 条件；实际 durable quorum 即可。列出的副本必须
 * 是 stage 冻结目标集合的子集，本层只核对证明与持久 stage/hold/chunkgen/chunk 记录的身份、
 * 长度、代际、目标副本一致；不一致即整批不写。`report_sha256`（报告逻辑摘要）与
 * `chunk_id`（块字节摘要）分别保留，本层不推断二者相等。
 *
 * 本层**绝不**把 chunkgen 的“最新代际”或调用方单独提供的 latest chunk 当成所有权证明：
 * 所有权来自 STAGE 已落盘的精确 reservation，最终删除授权仍须由后续 Phase B 证明。
 *
 * ## 与 GC eligibility 的边界
 *
 * PUBLISH 只写 `state=HELD`、`adopted=false`、`gc_eligible=false` 的 typed owner。普通块写入
 * 的 durable quorum、`adopted=false`、或任何“看起来新”的副本都不构成 owned-fresh 证明，
 * 因此都**不能**让本层写出 `gc_eligible=true`。未来若由 stage 专用写调用方提供“全部冻结
 * 目标副本都在 stage+reservation 下全新创建、未复用/恢复”的显式证明，那只能作为后续
 * Phase B 的 eligibility 输入；本切片不接收、不推断、不落盘该证明。正常发布的 durable
 * replica quorum 与 GC eligibility 是两件事。
 */

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "common/jsonutil.h"
#include "engine/lineage_report_ownership.h"
#include "engine/metastate.h"

namespace sp::engine::lineage_report_publish {

/** @brief 发布前对副本文件的显式调用方证明；本层不读文件。 */
struct PublishFileEvidence {
    /** @brief 精确的 stage 冻结块；`m_u64Reservation` 必须等于 stage 记录的预约代际。 */
    lineage_report_ownership::BlockHold m_block;
    /**
     * @brief 调用方证明：这些副本在 stage 精确预约代际上已持久化且逐字节核验。
     *
     * 必须是 stage 冻结目标集合的子集，并至少覆盖 durable quorum；空集或不足 quorum 时
     * 拒绝发布。本列表只是 durability/bytes 证明，**不是** Phase B 的 owned-fresh 证明。
     */
    std::vector<std::string> m_vDurablyVerifiedReplicas;
};

/** @brief 可选幂等回执；为空键表示本次发布不写幂等记录。 */
struct PublishIdempotency {
    std::string m_strTenant;
    std::string m_strKey;
    /** @brief 规范化请求指纹；必须为 64 位小写十六进制。 */
    std::string m_strFingerprint;
    uint64_t m_u64Status = 200;
    int64_t m_i64CreatedAtMs = 0;

    bool present() const { return !m_strKey.empty(); }
};

/** @brief PUBLISH 输入；所有身份字段必须与已落盘 STAGE 精确一致。 */
struct PublishBuildRequest {
    lineage_report_ownership::StageIdentity m_identity;
    PublishFileEvidence m_fileEvidence;
    /** @brief v2 receipt 中的 `header` 对象；原样写入，不由本层推断。 */
    Json m_jsHeader = Json::object();
    /** @brief v2 receipt 中的 `observed_at`；允许空串，有界且合法 UTF-8。 */
    std::string m_strObservedAt;
    /** @brief 当前 Raft 日志索引；写入对象记录 commit_index 与 chunkgen 不变量核对。 */
    uint64_t m_u64ApplyIndex = 0;
    /** @brief 调用方在 apply 内读到的 report_blob_gate fence。 */
    bool m_bGateEnabled = false;
    /** @brief 对象记录 created_at_ms；由 Leader 携带，apply 不读时钟；允许 0=未知。 */
    int64_t m_i64CreatedAtMs = 0;
    PublishIdempotency m_idempotency;
};

enum class PublishBuildStatus {
    kReady,
    kReplayExisting,      ///< 幂等键命中且状态自洽：返回既有回执，不写。
    kAlreadyReceived,     ///< 同 query 同摘要已可见：幂等返回，不写。
    kAlreadyPurged,       ///< 同 query 已清理：410，不写、不复活。
    kGateDisabled,
    kStageMissing,
    kStageConflict,
    kStageCorrupt,
    kHoldMissing,
    kHoldConflict,
    kHoldCorrupt,
    kChunkGenerationMissing,
    kChunkGenerationConflict,
    kChunkGenerationCorrupt,
    kChunkRecordMissing,
    kChunkRecordConflict,
    kChunkRecordCorrupt,
    kChunkStateNotCommitted,
    kFileEvidenceUnverified,
    kFileEvidenceMismatch,
    kQueryConflict,
    kObjectCollision,
    kOwnerCollision,
    kChunkRefCollision,
    kReportQuotaExceeded,
    kQuotaCorrupt,
    kStagingCounterCorrupt,
    kReportRecordCorrupt,
    kIdempotencyRecordCorrupt,
    kIdempotencyConflict,
    kStateAmbiguous,
    kInvalidRequest,
    kStorageFailure,
    kInternalError,
};

struct PublishBuildResult {
    PublishBuildStatus m_eStatus = PublishBuildStatus::kInvalidRequest;
    std::string m_strReason;
    std::vector<MetaState::RawWrite> m_vWrites;
    /** @brief kReady / kAlreadyReceived / kReplayExisting 时为对应回执响应。 */
    Json m_jsReceipt = Json::object();
};

/**
 * @brief v2 报告物理字节与逻辑摘要的只读验证结果（集成用，不是 PUBLISH 写入的一部分）。
 *
 * 背景：现有 v2 生产者先给报告加 `query_id`，再令
 * `report_sha256 = sha256Hex(canonicalJson(report))`，而 Blob 字节是
 * `dumpJson(report)`。默认 `Json` 对象按键升序，因此对合法 UTF-8 二者逐字节相同：当前
 * `report_sha256` 就是**规范报告正文**的 SHA-256，不是“去掉 checksum 字段后的正文”。
 * 既有读取路径用 `sha256Hex(raw_bytes)` 比较 `report_sha256`，与当前生产者一致。
 *
 * 未来 typed 读取应先验证物理字节摘要等于 hold/chunk 的 `chunk_id`；逻辑摘要则接受
 * `raw_bytes` 摘要或 `canonicalJson(parsed_bytes)` 摘要之一等于 `report_sha256`。即
 * typed accept = `m_bRawBytesMatchHold && (m_bRawBytesMatchReportSha ||
 * m_bCanonicalReportMatchesReportSha)`。这样既能兼容现有规范字节，也能兼容“存了非规范
 * 空白但逻辑报告规范摘要一致”的新生产者；两种都不匹配时必须拒绝，不得猜测
 * body-sans-checksum 之类未登记的方案。无 typed hold 的 legacy 记录仍应沿用既有
 * `m_bRawBytesMatchReportSha` 比较。
 */
struct ReportByteDigestEvidence {
    bool m_bBytesParsed = false;                   ///< 原始字节是严格 JSON。
    bool m_bRawBytesMatchHold = false;             ///< sha256(raw) == hold chunk_id。
    bool m_bRawBytesMatchReportSha = false;        ///< 既有 legacy/当前 v2 语义。
    bool m_bCanonicalReportMatchesReportSha = false; ///< sha256(canonical(parsed)) == report_sha256。
    std::string m_strReason;                       ///< 首个阻断原因；空表示没有额外错误。
};

/** @brief 只读验证；不写键、不读文件、不授权。 */
ReportByteDigestEvidence verifyReportByteDigests(std::string_view vRawBytes,
                                                 const std::string &strHoldChunkId,
                                                 const std::string &strReportSha256);

/**
 * @brief 构造 PUBLISH 的 checked RawWrite 集。
 *
 * 失败路径不返回任何写入；成功路径只包含本层声明的发布写入，且已经过精确 stage/hold/
 * chunkgen/chunk record/副本证明一致性核对。任一步读取失败、记录损坏或身份不符均 fail
 * closed，不返回部分写入。
 */
PublishBuildResult buildPublishWrites(MetaState &meta, const PublishBuildRequest &request);

}  // namespace sp::engine::lineage_report_publish
