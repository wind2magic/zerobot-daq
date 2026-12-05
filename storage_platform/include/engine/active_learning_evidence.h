#pragma once

/**
 * @file active_learning_evidence.h
 * @brief 主动学习固定证据的只读归一化与确认 CAS 纯逻辑。
 *
 * 边界（与 `docs/active-learning-evidence-artifacts.md`、
 * `docs/active-learning-workflow-contract.md` 对齐）：
 *   - 本模块只消费调用方提供的只读证据访问器（`EvidenceReadSource`）；不直接
 *     访问 RocksDB、Blob、Raft、文件系统、时钟或网络，也不写任何记录。
 *   - 归一化只承认已固定（package/version/manifest_digest/path/sha256）的文件；
 *     原始 HDF5 摘要、派生 episode/index 与转换报告逐项核对，不能用裸
 *     `episode_id`、文件 mtime 或快照成员冒充。
 *   - 质量合格/拒绝只来自服务端既有质检流转与 `workflow::admission`；证据文件
 *     自填的 `qualified`/`complete` 不构成结论。
 *   - 确认 CAS 只重算元数据状态（包版本、质检流转、训练 split 键），不读 Blob、
 *     不读时钟、不重新解析外部文件，因此可在 apply 内确定性执行。
 */

#include <cstddef>
#include <cstdint>
#include <string>

#include "common/jsonutil.h"

namespace sp::engine {

/// 单个证据文件允许读取的原文件字节上限；与反馈检查的 8 MiB 上限一致。
inline constexpr std::size_t kActiveLearningEvidenceMaxArtifactBytes = 8U * 1024U * 1024U;
/// 单次库存/结果清单允许的 episode 数上限；超出整份拒绝，不截断后声称完整。
inline constexpr std::size_t kActiveLearningEvidenceMaxEpisodes = 512;
/// 单个分组或引用数组上限。
inline constexpr std::size_t kActiveLearningEvidenceMaxRefsPerField = 32;
/// 单个字符串字段的 UTF-8 字节上限。
inline constexpr std::size_t kActiveLearningEvidenceMaxStringBytes = 4096;
/// 实际使用证据的父链与运行时清单上限。
inline constexpr std::size_t kActiveLearningEvidenceMaxParentChain = 32;
inline constexpr std::size_t kActiveLearningEvidenceMaxRuntimeLists = 64;
/// 保护成员三元组上限。
inline constexpr std::size_t kActiveLearningEvidenceMaxProtectedMembers = 2048;
/// 确认 CAS 允许的 guard 条目上限（每类）。
inline constexpr std::size_t kActiveLearningEvidenceMaxGuardEntries = 4096;

/**
 * @brief 证据读取结果分类。
 *
 * 归一化层只对顶层 artifact 直接采用 HTTP 状态；嵌套 episode 证据读取失败通常
 * 降级为该 episode 的 `pending_evidence`/`invalid`，并写 gap，不伪造完整。
 */
enum class EvidenceReadStatus {
    kOk = 0,
    kNotFound = 404,
    kInvalid = 422,
    kTooLarge = 413,
    kConflict = 409,
    kUnavailable = 503,
};

/**
 * @brief 只读证据访问器。
 *
 * 引擎实现把固定包版本、Blob 字节、质检流转与训练 split 键映射到这些方法；
 * 单测实现用内存中的真实字节和真实 SHA-256 构造同一语义。实现不得写库、读时钟
 * 或改变任何状态。
 */
class EvidenceReadSource {
public:
    virtual ~EvidenceReadSource() = default;

    /**
     * @brief 读取一个完整固定 artifact 引用。
     *
     * 引用必须包含 `package_id/version/manifest_digest/path/sha256`；实现必须校验
     * 项目归属、PUBLISHED 状态、Manifest 唯一路径、已提交 Blob、实际字节摘要，
     * 并输出与 `inspectActiveLearningFeedback` 同形的归一化 artifact 对象。
     */
    virtual bool readArtifact(const Json &jsRef, std::string &strBytes, Json &jsArtifact,
                              std::string &strCode, std::string &strMessage,
                              EvidenceReadStatus &eStatus) = 0;

    /**
     * @brief 读取固定包版本视图。
     *
     * 输出至少 `{package_id,version,state,manifest_digest,manifest:{entries:[...]}}`；
     * 每个条目补齐 `path/role/blob_id/sha256/size_bytes/committed`（不可得时
     * committed=false 且不填摘要）。项目归属由实现校验，跨项目按不存在处理。
     */
    virtual bool readVersion(const std::string &strPackageId, std::uint64_t u64Version,
                             Json &jsVersion, std::string &strError) = 0;

    /**
     * @brief 读取单集质检流转记录。
     * @param bPresent 键不存在时为 false；此时返回 true。
     * @return JSON 损坏或读取不可用时返回 false。
     */
    virtual bool readQualityFlow(const std::string &strPackageId, std::uint64_t u64EpisodeIndex,
                                 Json &jsFlow, bool &bPresent, std::string &strError) = 0;

    /**
     * @brief 读取训练 split 键。
     * @param strKind `batch` 或 `source`，对应 `training/split` 与 `training/source-split`。
     * @param bPresent 键不存在时为 false；此时返回 true。
     * @return JSON 损坏或读取不可用时返回 false。
     */
    virtual bool readSplit(const std::string &strKind, const std::string &strKey, Json &jsSplit,
                           bool &bPresent, std::string &strError) = 0;

    /**
     * @brief 读取已提交 Blob 对象状态（确认 CAS 的 object guard）。
     *
     * 输出 `{tenant,state,sha256,size_bytes}`；不存在时 `bPresent=false`。实现只读
     * 元数据，不读 Blob 正文。跨项目对象按不可见处理（`bPresent=false`）。
     */
    virtual bool readObject(const std::string &strBlobId, Json &jsObject, bool &bPresent,
                            std::string &strError) = 0;

    /**
     * @brief 按固定 artifact 引用复核实际 Blob 字节摘要，不要求返回完整正文。
     *
     * 默认实现退化为 `readArtifact`，供内存测试源使用；引擎实现应覆盖为分块流式
     * 摘要，避免原始 HDF5 等真实大文件受 JSON/控制证据的 8 MiB 读取上限影响。
     * 只有实际摘要、Manifest/对象元数据摘要和引用摘要三者一致时才返回 true。
     *
     * @param strSha256Out 实际字节的 SHA-256（64 位小写十六进制）。
     * @param u64SizeOut 实际字节大小。
     */
    virtual bool readArtifactDigest(const Json &jsRef, std::string &strSha256Out,
                                    std::uint64_t &u64SizeOut, std::string &strCode,
                                    std::string &strMessage,
                                    EvidenceReadStatus &eStatus) {
        std::string strBytes;
        Json jsArtifact;
        if (!readArtifact(jsRef, strBytes, jsArtifact, strCode, strMessage, eStatus)) {
            return false;
        }
        if (!jsArtifact.is_object()) {
            eStatus = EvidenceReadStatus::kInvalid;
            strCode = "invalid_evidence";
            strMessage = "artifact 读取结果不是对象";
            return false;
        }
        strSha256Out = jsArtifact.value("sha256", std::string());
        u64SizeOut = jsArtifact.value("size_bytes", std::uint64_t{0});
        return !strSha256Out.empty();
    }
};

/** @brief 归一化与 guard 生成的返回值；失败时带稳定 code/status。 */
struct PreparedEvidence {
    bool m_bOk = false;
    int m_nStatus = 422;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsRecord = Json::object();
    Json m_jsGuards = Json::object();
};

/**
 * @brief 归一化一份固定证据 artifact。
 *
 * @param strProject 当前项目；空串按 403 project_required 拒绝。
 * @param strKind `feedback` / `inventory` / `record`。
 * @param jsArtifact 固定 artifact 引用（feedback/inventory/record 原始文件）。
 * @return 成功时 `m_jsRecord={kind,artifact,...}`，`m_jsGuards` 为确认 CAS 快照。
 */
PreparedEvidence prepareActiveLearningEvidenceRecord(const std::string &strProject,
                                                     const std::string &strKind,
                                                     const Json &jsArtifact,
                                                     EvidenceReadSource &source);

/**
 * @brief 以当前元数据重算 guard 并做确定性 CAS。
 *
 * 只比较 guard 中已捕获的包版本/质检流转/split 键状态；任一条目缺失、变化或不可
 * 解析都返回 false。不读 Blob、不读时钟、不写状态。
 */
bool activeLearningEvidenceGuardsCurrent(const std::string &strProject, const Json &jsGuards,
                                         EvidenceReadSource &source, std::string &strReason);

}  // namespace sp::engine
