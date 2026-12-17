/**
 * @file engine_blob.cpp
 * @brief 上传会话、Blob 读取与副本复制的实现。
 *
 * 约束：
 *   - 命令字段与错误码是对外契约，行为保持不变。
 *   - 分片校验在读入时完成，摘要不符即拒绝，不落盘半份数据。
 *   - 复制按目标节点逐个写入，任一失败即停止并保留已确认进度。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/range.h"
#include "common/timeutil.h"
#include "engine/chunkstore.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/placement.h"

namespace sp {
namespace engine {

// 上传接口

EngineResult DistributedEngine::createUpload(const std::string &strProjectId, uint64_t u64Size,
                                            const std::string &strSha256,
                                            const std::string &strFilename,
                                            const std::string &strUploadedById,
                                            const std::string &strUploadedByName,
                                            const std::string &strIdempotencyKey) {
    // 文件名是展示元数据：只回显在列表里
    //
    // - 绝不参与寻址、落盘路径或摘要。
    // - 拒绝控制字符与路径分隔符：它不是路径，接受它们只会让"文件名"与"清单路径"被使用者混为一谈
    // 长度按字节限制，避免无界记录。
    // - 控制字符在下面的逐字节检查里统一拒绝（含 JSON \u0000）；这里只拦路径分隔符。
    if (strFilename.size() > 255 ||
        strFilename.find_first_of(std::string("\\/", 2)) != std::string::npos) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "filename 非法（最长 255 字节，不含控制字符或路径分隔符）"}}}}};
    }
    for (unsigned char ch : strFilename) {
        if (ch < 0x20 || ch == 0x7f) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "filename 非法（最长 255 字节，不含控制字符或路径分隔符）"}}}}};
        }
    }
    // - 幂等：同（项目, 键）返回原结果。
    // - 幂等键按操作分域（§3.1 已知差异 2）：不同端点复用同一个客户端键不会互相回放。
    const std::string strScopedKey = scopeIdempotencyKey("upload", "", strIdempotencyKey);
    // - 幂等指纹只覆盖本次请求的业务输入（upload_id/blob_id/expires_at 是本次生成，不入指纹）。
    const std::string strFingerprint = idempotencyFingerprint(
        Json{{"project_id", strProjectId}, {"size", u64Size}, {"sha256", strSha256}});
    if (!strScopedKey.empty()) {
        // - 同键异内容必须 409（api.md 幂等语义）：fingerprint 在整条记录里
        // （getIdempotency 只返回响应体，所以这里额外读一次 getIdempotencyRecord）。
        if (const auto optRecord = m_meta->getIdempotencyRecord(strProjectId, strScopedKey);
            optRecord.has_value()) {
            const std::string strStored = optRecord->value("fingerprint", std::string());
            if (!strStored.empty() && !strFingerprint.empty() && strStored != strFingerprint) {
                return {409, Json{{"error", {{"code", "idempotency_conflict"},
                                                 {"message", "同一幂等键的请求内容不同"}}}}};
            }
        }
        if (const auto optCached = m_meta->getIdempotency(strProjectId, strScopedKey);
            optCached.has_value()) {
            EngineResult resReplay;
            resReplay.m_nStatus = optCached->first;
            resReplay.m_jsBody = parseJsonStrict(optCached->second, "replay");
            return resReplay;
        }
    }
    // 普通上传入口必须在新建会话前执行配置的硬上限：容量足够与否不能替代
    // MAX_FILE_SIZE / MAX_PARTS。先检查声明长度，再用 (size-1)/part+1 计算分片数，
    // 避免 size+part-1 在极端值上溢出。
    if (u64Size > m_config.m_u64MaxFileSize) {
        return {413, {{"error", {{"code", "request_too_large"},
                                 {"message", "声明文件大小超过服务端上限"}}}}};
    }
    if (m_config.m_u64PartSize == 0) {
        return {500, {{"error", {{"code", "internal_error"},
                                 {"message", "服务端分片大小配置无效"}}}}};
    }
    if (u64Size > 0) {
        const uint64_t u64RequiredParts = (u64Size - 1) / m_config.m_u64PartSize + 1;
        if (u64RequiredParts > m_config.m_u64MaxParts) {
            return {413, {{"error", {{"code", "request_too_large"},
                                     {"message", "声明文件所需分片数超过服务端上限"}}}}};
        }
    }
    m_store->checkSpace(u64Size);
    UploadState state;
    state.m_strUploadId = randomId();
    state.m_strBlobId = randomId();
    state.m_strProjectId = strProjectId;
    state.m_u64Size = u64Size;
    state.m_strSha256 = strSha256;
    state.m_u64PartSize = m_config.m_u64PartSize;
    state.m_strState = "OPEN";
    // - 会话存活期：UPLOAD_TTL_SECONDS 优先（下沉到秒级便于运维/测试），否则用天数。
    const int64_t i64TtlSeconds =
        m_config.m_nUploadTtlSeconds > 0
            ? static_cast<int64_t>(m_config.m_nUploadTtlSeconds)
            : 86400LL * std::max(1, m_config.m_nUploadTtlDays);
    state.m_strExpiresAt = formatRfc3339(nowUtc() + std::chrono::seconds(i64TtlSeconds));
    // - 创建时刻由 Leader 写进会话记录（apply 不读时钟）：列表按它倒序，旧记录缺失时
    // 回落到 expires_at。
    state.m_strCreatedAt = nowRfc3339();
    state.m_strFilename = strFilename;
    // - 上传者由网关的认证上下文带入；展示用，不参与鉴权（权限仍按请求逐次校验）。
    state.m_strUploadedById = strUploadedById;
    state.m_strUploadedByName = strUploadedByName;

    Json jsOut = {{"upload_id", state.m_strUploadId},
                  {"project_id", strProjectId},
                  {"blob_id", state.m_strBlobId},
                  {"size", state.m_u64Size},
                  {"sha256", state.m_strSha256},
                  {"part_size", state.m_u64PartSize},
                  {"state", state.m_strState},
                  {"expires_at", state.m_strExpiresAt},
                  {"created_at", state.m_strCreatedAt},
                  {"filename", state.m_strFilename},
                  {"uploaded_by_id", state.m_strUploadedById},
                  {"uploaded_by_name", state.m_strUploadedByName}};
    // - 上传会话经 Raft 提交（会话与会话元数据须在多节点一致），幂等记录同一命令
    // 的同一 WriteBatch：同键并发不会建两个会话，崩溃也不分叉。
    const auto optResult = commit(withIdempotencyCreatedAt(
        withIdempotencyFingerprint(
            cmd::encodePutUpload(state.m_strUploadId, strProjectId, packUploadState(state),
                                 strProjectId, strScopedKey, 201, dumpJson(jsOut)),
            strFingerprint),
        epochMsNow()));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "上传会话未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "put_upload 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "上传会话未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "上传会话未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut;
    resOut.m_nStatus = 201;
    resOut.m_jsBody = jsApply.value("response", jsOut);
    Metrics::instance().increment("sp_uploads_created_total");
    return resOut;
}

EngineResult DistributedEngine::getUpload(const std::string &strProjectId,
                                          const std::string &strUploadId) {
    const UploadState state = loadUploadState(strProjectId, strUploadId);
    if (state.m_strUploadId.empty()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "上传会话不存在"}}}}};
    }
    if (state.m_strState == "EXPIRED") {
        return {410, {{"error", {{"code", "upload_expired"}, {"message", "上传会话已过期"}}}}};
    }
    Json jsParts = Json::array();
    for (const UploadPartRecord &part : state.m_vParts) {
        jsParts.push_back({{"number", part.m_nNumber},
                           {"size", part.m_u64Size},
                           {"sha256", part.m_strSha256}});
    }
    Json jsOut = {{"upload_id", state.m_strUploadId},
                   {"blob_id", state.m_strBlobId},
                   {"size", state.m_u64Size},
                   {"sha256", state.m_strSha256},
                   {"part_size", state.m_u64PartSize},
                   {"state", state.m_strState},
                   {"expires_at", state.m_strExpiresAt},
                   {"created_at", state.m_strCreatedAt},
                   {"completed_at", state.m_strCompletedAt},
                   {"filename", state.m_strFilename},
                   {"uploaded_by_id", state.m_strUploadedById},
                   {"uploaded_by_name", state.m_strUploadedByName},
                   {"parts", jsParts}};
    // - 装配诊断字段（只在复制边界之后、且确有装配状态时出现）：运维与回归据此判断
    // "哪一代在装配、租约/总期限何时到、为什么被结束"。缺省不出现，旧客户端不受影响。
    if (resumableUploadAssemblyEnabled() &&
        (state.m_u64AssemblyEpoch != 0 || !state.m_strExpireReason.empty())) {
        jsOut["assembly_epoch"] = state.m_u64AssemblyEpoch;
        jsOut["assembly_lease_expires_ms"] = state.m_i64AssemblyLeaseExpiresMs;
        jsOut["assembly_deadline_ms"] = state.m_i64AssemblyDeadlineMs;
        if (!state.m_strExpireReason.empty()) {
            jsOut["expire_reason"] = state.m_strExpireReason;
        }
    }
    return {200, jsOut};
}

EngineResult DistributedEngine::listUploads(const std::string &strProjectId, int nLimit,
                                                const std::string &strCursor,
                                                const std::string &strState) {
    // 只读：直接读本节点已提交的上传会话（upload-session/<project>/ 前缀）
    //
    // - COMPLETE 会话不会被过期回收（expireStaleUploads 只处理 OPEN/ASSEMBLING），
    // 因此它是"已上传文件"的权威记录；不需要为它复制一份浏览器状态。
    if (nLimit < 1 || nLimit > 200) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "limit 必须在 1–200 之间"}}}}};
    }
    if (!strState.empty() && strState != "OPEN" && strState != "ASSEMBLING" &&
        strState != "COMPLETE" && strState != "EXPIRED") {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "state 只能是 OPEN/ASSEMBLING/COMPLETE/EXPIRED"}}}}};
    }
    std::vector<UploadState> vStates;
    for (const std::string &strJson : m_meta->listUploadSessions(strProjectId)) {
        UploadState state = unpackUploadState(strJson);
        // - 防御损坏/跨项目记录：键带项目段，但记录正文才是权威。
        if (state.m_strUploadId.empty() || state.m_strProjectId != strProjectId) {
            continue;
        }
        if (!strState.empty() && state.m_strState != strState) {
            continue;
        }
        vStates.push_back(std::move(state));
    }
    // 按创建时刻倒序；旧记录没有 created_at（加字段前写入）时排在所有有时刻的记录之后
    //
    // - 它们之间再按 expires_at 倒序。
    // - 不能直接把旧记录按 expires_at 与其他记录的 created_at 混排：expires_at = created_at + TTL，
    // 旧记录会凭空"晚 7 天"，新上传反而排在它们下面（实际回归里出现过）。
    // - 同一时刻以 upload_id 倒序做确定性次序，游标才有稳定语义。
    const auto fnSortKey = [](const UploadState &state) -> const std::string & {
        return state.m_strCreatedAt.empty() ? state.m_strExpiresAt : state.m_strCreatedAt;
    };
    std::sort(vStates.begin(), vStates.end(), [&fnSortKey](const UploadState &a, const UploadState &b) {
        const bool bKnownA = !a.m_strCreatedAt.empty();
        const bool bKnownB = !b.m_strCreatedAt.empty();
        if (bKnownA != bKnownB) {
            return bKnownA;  // 有时刻的记录在前；旧记录垫底
        }
        const std::string &strKeyA = fnSortKey(a);
        const std::string &strKeyB = fnSortKey(b);
        if (strKeyA != strKeyB) {
            return strKeyA > strKeyB;
        }
        return a.m_strUploadId > b.m_strUploadId;
    });
    size_t nStart = 0;
    if (!strCursor.empty()) {
        const auto itCursor = std::find_if(
            vStates.begin(), vStates.end(),
            [&strCursor](const UploadState &state) { return state.m_strUploadId == strCursor; });
        if (itCursor == vStates.end()) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "cursor 无效或对应的上传记录已不存在"}}}}};
        }
        nStart = static_cast<size_t>(std::distance(vStates.begin(), itCursor)) + 1;
    }
    const size_t nEnd =
        std::min(vStates.size(), nStart + static_cast<size_t>(nLimit));
    Json jsItems = Json::array();
    for (size_t nIndex = nStart; nIndex < nEnd; ++nIndex) {
        const UploadState &state = vStates[nIndex];
        // - 归属：发布把 Blob 并入数据包后，上传记录仍保留为历史，但不再可删除/复用。
        Json jsPackage = nullptr;
        Json jsPackageVersion = nullptr;
        if (const auto optOwnerRaw =
                m_meta->getGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(state.m_strBlobId));
            optOwnerRaw.has_value()) {
            try {
                const Json jsOwner = parseJsonStrict(*optOwnerRaw, "BlobOwner");
                const std::string strOwnerPackage = stringOrEmpty(jsOwner, "package_id");
                if (!strOwnerPackage.empty()) {
                    jsPackage = strOwnerPackage;
                    jsPackageVersion = jsOwner.value("version", uint64_t{0});
                }
            } catch (const std::exception &) {
                // - 归属记录损坏：按"已归属但未知包"展示，绝不当成可删除的未归属文件。
                jsPackage = std::string();
            }
        }
        // - 传输耗时 = 完成时刻 - 创建时刻（旧记录缺少任一时间则未知）。
        Json jsDuration = nullptr;
        if (!state.m_strCreatedAt.empty() && !state.m_strCompletedAt.empty()) {
            const auto optCreated = parseRfc3339(state.m_strCreatedAt);
            const auto optCompleted = parseRfc3339(state.m_strCompletedAt);
            if (optCreated.has_value() && optCompleted.has_value()) {
                const auto i64Seconds = std::chrono::duration_cast<std::chrono::seconds>(
                                            *optCompleted - *optCreated).count();
                jsDuration = i64Seconds >= 0 ? Json(i64Seconds) : Json(nullptr);
            }
        }
        jsItems.push_back({{"upload_id", state.m_strUploadId},
                           {"blob_id", state.m_strBlobId},
                           {"filename", state.m_strFilename},
                           {"size", state.m_u64Size},
                           {"sha256", state.m_strSha256},
                           {"state", state.m_strState},
                           {"created_at", state.m_strCreatedAt},
                           {"completed_at", state.m_strCompletedAt},
                           {"duration_seconds", jsDuration},
                           {"uploaded_by_id", state.m_strUploadedById},
                           {"uploaded_by_name", state.m_strUploadedByName},
                           {"package_id", jsPackage},
                           {"package_version", jsPackageVersion},
                           {"expires_at", state.m_strExpiresAt}});
    }
    Json jsOut = {{"items", jsItems},
                  {"next_cursor", nEnd < vStates.size()
                                      ? Json(vStates[nEnd - 1].m_strUploadId)
                                      : Json(nullptr)}};
    return {200, jsOut};
}

EngineResult DistributedEngine::deleteUpload(const std::string &strProjectId,
                                              const std::string &strUploadId) {
    const UploadState state = loadUploadState(strProjectId, strUploadId);
    if (state.m_strUploadId.empty()) {
        // - 幂等删除：重复请求（或响应丢失后的重试）返回成功，不把"已经删掉"报成 404。
        return {200, {{"upload_id", strUploadId}, {"blob_id", ""}, {"deleted", false}}};
    }
    // - 归属预检只为给出更准确的状态码；真正裁决在 apply 内（并发发布可能刚写完归属）。
    if (const auto optOwnerRaw =
            m_meta->getGeneric(MetaState::cfMeta(), MetaState::keyBlobOwner(state.m_strBlobId));
        optOwnerRaw.has_value()) {
        try {
            const Json jsOwner = parseJsonStrict(*optOwnerRaw, "BlobOwner");
            const std::string strOwnerPackage = stringOrEmpty(jsOwner, "package_id");
            if (!strOwnerPackage.empty()) {
                return {409, {{"error", {{"code", "blob_owned"},
                                         {"message", "文件已并入数据包，只能在数据包中删除"},
                                         {"package_id", strOwnerPackage}}}}};
            }
        } catch (const std::exception &) {
            return {409, {{"error", {{"code", "blob_owned"},
                                     {"message", "Blob 归属记录不可解析，拒绝删除"}}}}};
        }
    }
    const auto optResult = commit(cmd::encodeDeleteUpload(strProjectId, strUploadId));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "删除未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "delete_upload 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "删除未提交，写入未达多数派"}}}}};
    }
    if (!jsApply.value("ok", false)) {
        const std::string strCode = stringOrEmpty(jsApply, "code");
        if (strCode == "blob_owned") {
            Json jsError = {{"code", "blob_owned"},
                            {"message", stringOrEmpty(jsApply, "message")}};
            if (jsApply.contains("package_id")) {
                jsError["package_id"] = jsApply["package_id"];
            }
            return {409, {{"error", jsError}}};
        }
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", stringOrEmpty(jsApply, "message")}}}}};
    }
    return {200, {{"upload_id", strUploadId},
                  {"blob_id", state.m_strBlobId},
                  {"deleted", jsApply.value("deleted", true)}}};
}

EngineResult DistributedEngine::putPart(const std::string &strProjectId,
                                        const std::string &strUploadId, int nPartNumber,
                                        const char *pData, uint64_t u64Length,
                                        const std::string &strDeclaredSha256) {
    // - X-Content-SHA256 是分片接口的必带头（api.md §5.1）：缺失或格式非法即 400，
    // 先于会话查找判定；否则缺头请求会被误报为 404，掩盖调用方错误。
    if (strDeclaredSha256.size() != 64 ||
        strDeclaredSha256.find_first_not_of("0123456789abcdef") != std::string::npos) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "缺少或非法的 X-Content-SHA256 头"}}}}};
    }
    UploadState state = loadUploadState(strProjectId, strUploadId);
    if (state.m_strUploadId.empty()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "上传会话不存在"}}}}};
    }
    if (state.m_strState != "OPEN") {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "会话不接受分片"}}}}};
    }
    // part_size 是状态机写入的私有字段
    //
    // - 正常路径恒为配置正数；记录损坏或来自旧格式时可能为 0，直接当除数会 SIGFPE
    // 打死整个进程（本函数跑在HTTP 线程上）。
    // - 按服务端记录损坏回答，且不用 503 这类可重试状态码：同一份坏记录重试不会自愈。
    if (state.m_u64PartSize == 0) {
        return {500, {{"error", {{"code", "internal_error"},
                                 {"message", "上传会话记录损坏"}}}}};
    }
    const int nParts = state.m_u64Size == 0
                           ? 0
                           : static_cast<int>((state.m_u64Size + state.m_u64PartSize - 1) /
                                              state.m_u64PartSize);
    if (nPartNumber < 0 || nPartNumber >= nParts) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "分片号超出范围"}}}}};
    }
    const uint64_t u64Offset = static_cast<uint64_t>(nPartNumber) * state.m_u64PartSize;
    const uint64_t u64Expected = std::min<uint64_t>(state.m_u64PartSize,
                                                     state.m_u64Size - u64Offset);
    // 直接对现有 pData/length 计算摘要
    //
    // - 不构造等长字符串。
    // - 此前为算哈希把最大 1 GiB 分片整份复制一份，峰值内存凭空翻倍；sha256Hex 接收 string_view，
    // 可安全指向调用方缓冲（本函数内不释放）。
    // - 长度/摘要校验与幂等判定的语义完全不变。
    // - 测试缝：摘要计算之前触发一次，用于在哈希时刻读活内存（VmSize）断言没有等长副本。
    // - 生产恒为空。
    if (m_fnTestBeforePartHash) {
        m_fnTestBeforePartHash();
    }
    const std::string strChunkId = sha256Hex(std::string_view(pData, static_cast<size_t>(u64Length)));
    // 已记录同分片优先判定：内容相同幂等返回
    //
    // - 不同内容拒绝（不静默覆盖）。
    // - 必须先于长度/摘要校验，否则重传不同内容（长度也不同）会被报成 422 长度不符，
    // 而契约要求这类冲突是409 part_conflict。
    // - 这里只是快速失败；并发/重放场景下真正的裁决在状态机内（applyPutUploadPart
    // 复核分片号与内容）。
    for (const UploadPartRecord &part : state.m_vParts) {
        if (part.m_nNumber != nPartNumber) {
            continue;
        }
        if (part.m_u64Size == u64Length && part.m_strSha256 == strChunkId) {
            return {200, {{"number", nPartNumber}, {"size", u64Length}, {"sha256", strChunkId}}};
        }
        return {409, {{"error", {{"code", "part_conflict"},
                                 {"message", "该分片已记录为不同内容"}}}}};
    }
    if (u64Length != u64Expected) {
        return {422, {{"error", {{"code", "checksum_mismatch"}, {"message", "分片长度不符"}}}}};
    }
    if (strChunkId != strDeclaredSha256) {
        return {422, {{"error", {{"code", "checksum_mismatch"}, {"message", "分片 SHA-256 不匹配"}}}}};
    }
    if (!commandVersionAcceptedForSubmission(cmd::kUploadPartAtomicCommandVersion)) {
        return {503, {{"error", {{"code", "cluster_version_too_old"},
                                 {"message", "原子分片写入要求全部成员支持命令版本 8"}}}}};
    }
    // 分片内容按"上传对象所在副本组"落盘并复制：分片与完成请求可能落在不同节点
    //
    // - 若只写接入节点的本地 ChunkStore，完成时在别的节点（或接入节点故障后）就读不到已确认分片。
    // - 按对象的 Placement Group 复制，使任一副本节点都能完成合并。
    const uint32_t u32PgId = m_placement->pgForObject(state.m_strBlobId);
    const std::vector<std::string> vReplicas =
        m_placement->groupForPg(u32PgId).m_vReplicaNodes;
    // - 与整块/装配路径一致：委托共用 helper（分配/复核/落盘/复制/提交 + 预约冲突重试，
    // 分片以上传 ID 作为请求 ID（staging 目录名）。
    ChunkWriteRequest writeRequest;
    writeRequest.m_strObjectId = state.m_strUploadId;
    writeRequest.m_u32Index = 0;
    writeRequest.m_strChunkId = strChunkId;
    writeRequest.m_pData = pData;
    writeRequest.m_u64Length = u64Length;
    writeRequest.m_u32PgId = u32PgId;
    writeRequest.m_vReplicas = vReplicas;
    writeRequest.m_strUploadProjectId = strProjectId;
    writeRequest.m_strUploadId = strUploadId;
    writeRequest.m_nUploadPartNumber = nPartNumber;
    const ChunkWriteResult writeResult = writeChunkWithReservationRetry(writeRequest);
    if (writeResult.m_eOutcome == ChunkWriteOutcome::kStorageError) {
        return {500, {{"error", {{"code", "internal_error"},
                                 {"message", "分片落盘失败: " + writeResult.m_strError}}}}};
    }
    // - 容量不足：本地或副本写门槛未达且原因确为容量 → 507。
    if (writeResult.m_eOutcome == ChunkWriteOutcome::kInsufficientStorage) {
        return {507, {{"error", {{"code", "insufficient_storage"},
                                 {"message", "容量不足，分片写入被拒绝"}}}}};
    }
    if (writeResult.m_eOutcome == ChunkWriteOutcome::kGenerationStale) {
        // - 可区分错误码：并发 alloc 交错导致预约持续冲突，客户端可重试。
        return {503, {{"error", {{"code", "chunk_generation_conflict"},
                                 {"message", "分片代际预约持续冲突，请重试"}}}}};
    }
    if (writeResult.m_eOutcome == ChunkWriteOutcome::kUploadRejected ||
        writeResult.m_eOutcome == ChunkWriteOutcome::kAssemblyRejected) {
        const std::string &strCode = writeResult.m_strRejectCode;
        const int nStatus = strCode == "not_found" ? 404 :
            (strCode == "upload_expired" ? 410 :
             (strCode == "cluster_version_too_old" ? 503 :
              (strCode == "forbidden" ? 403 :
               (strCode == "invalid_request" ? 400 : 409))));
        return {nStatus, {{"error", {{"code", strCode},
                                     {"message", "上传分片状态已变化，未登记进度"}}}}};
    }
    if (writeResult.m_eOutcome != ChunkWriteOutcome::kOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "分片块元数据未提交，写入未达多数派"}}}}};
    }
    if (m_fnTestPutPartBeforeProgress) {
        auto fnHook = std::move(m_fnTestPutPartBeforeProgress);
        m_fnTestPutPartBeforeProgress = nullptr;
        fnHook();
    }
    // - 块记录、分片进度及引用索引已在 put_upload_part_v2 中原子提交。
    Metrics::instance().increment("sp_bytes_received_total", static_cast<int64_t>(u64Length));
    return {200, {{"number", nPartNumber}, {"size", u64Length}, {"sha256", strChunkId}}};
}

EngineResult DistributedEngine::putPartStream(
    const std::string &strProjectId, const std::string &strUploadId, int nPartNumber,
    uint64_t u64Length, const std::function<size_t(char *, size_t)> &fnRead,
    const std::string &strDeclaredSha256) {
    if (!fnRead || u64Length > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return {400, {{"error", {{"code", "invalid_request"},
                                  {"message", "分片流读取器或长度非法"}}}}};
    }
    if (u64Length > m_config.m_u64PartSize) {
        return {422, {{"error", {{"code", "checksum_mismatch"},
                                  {"message", "分片长度超过服务端分片上限"}}}}};
    }
    // - 正文所有权在引擎边界内：网关不再整包聚合。这里保留现有 putPart 的校验、幂等
    // 和复制语义，避免两条入口产生不同的状态机判定；读取过程中不再额外复制缓冲。
    std::string strData(static_cast<size_t>(u64Length), '\0');
    size_t nOffset = 0;
    while (nOffset < strData.size()) {
        const size_t nRead = fnRead(strData.data() + nOffset, strData.size() - nOffset);
        if (nRead == 0 || nRead > strData.size() - nOffset) {
            return {400, {{"error", {{"code", "invalid_request"},
                                      {"message", "分片正文提前结束或读取长度异常"}}}}};
        }
        nOffset += nRead;
    }
    return putPart(strProjectId, strUploadId, nPartNumber, strData.data(), u64Length,
                   strDeclaredSha256);
}

EngineResult DistributedEngine::completeUpload(const std::string &strProjectId,
                                               const std::string &strUploadId) {
    UploadState state = loadUploadState(strProjectId, strUploadId);
    if (state.m_strUploadId.empty()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "上传会话不存在"}}}}};
    }
    // 复制边界之后（feature/resumable_upload_assembly 启用）走带代次的装配协议：所有权（epoch /
    // 租约/ 总期限）是唯一的裁决依据
    //
    // - 无代次的 begin/complete 在 apply 一律被拒绝。
    // - 边界之前保持历史行为（重放旧日志与旧客户端都不受影响）。
    if (resumableUploadAssemblyEnabled()) {
        return completeUploadAssembling(strProjectId, strUploadId, state);
    }
    // - COMPLETE → 幂等返回 200（现有行为）。
    // - EXPIRED → 410（api.md 已登记 410 upload_expired），不再进入装配。
    if (state.m_strState == "EXPIRED") {
        return {410, {{"error", {{"code", "upload_expired"}, {"message", "上传会话已过期"}}}}};
    }
    if (state.m_strState == "COMPLETE") {
        return {200, {{"blob_id", state.m_strBlobId},
                       {"size", state.m_u64Size},
                       {"sha256", state.m_strSha256},
                       {"state", "COMPLETE"}}};
    }
    // - ASSEMBLING：另一次 complete（客户端超时重试）正在进行装配。本次不重复装配，
    // 轮询会话状态：装配完成 → 幂等 200；会话 EXPIRED → 410；否则短等后再判。
    if (state.m_strState == "ASSEMBLING") {
        return waitForAssemblingOutcome(strProjectId, strUploadId, state);
    }
    // 其余（OPEN）：先校验分片完整
    //
    // - 再经 begin_assemble 把会话 CAS 推进到 ASSEMBLING。
    // - part_size 同 putPart的约束：记录损坏/旧格式下可能为 0，不能当除数（SIGFPE）；与 putPart
    // 取同一响应（500 internal_error），不是可重试类状态码。
    if (state.m_u64PartSize == 0) {
        return {500, {{"error", {{"code", "internal_error"},
                                 {"message", "上传会话记录损坏"}}}}};
    }
    const int nParts = state.m_u64Size == 0
                           ? 0
                           : static_cast<int>((state.m_u64Size + state.m_u64PartSize - 1) /
                                              state.m_u64PartSize);
    if (static_cast<int>(state.m_vParts.size()) != nParts) {
        return {409, {{"error", {{"code", "invalid_state"}, {"message", "分片不完整"}}}}};
    }
    // - begin_assemble：并发/重放的裁决在 apply 内（条件 CAS：当前须为 OPEN）。
    const auto optBegin = proposeBeginAssemble(state);
    if (!optBegin.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "装配状态未提交，写入未达多数派"}}}}};
    }
    if (!optBegin->value("ok", false)) {
        // - CAS 失败：会话在预读之后被并发推进（另一次 complete 或过期回收）。复核
        // 当前状态并按幂等/过期语义回答，绝不重复装配（并发控制）。
        const std::string strCode = stringOrEmpty(*optBegin, "code");
        if (strCode == "session_not_found") {
            return {404, {{"error", {{"code", "not_found"}, {"message", "上传会话不存在"}}}}};
        }
        const UploadState cur = loadUploadState(strProjectId, strUploadId);
        return resolveCompleteConflict(strProjectId, strUploadId, cur);
    }
    // 装配（本地块读写
    //
    // - 不进 apply）：流式合并，逐块落盘+复制+提交，增量算整文件 SHA-256。
    // - 内存上界是"一个对象块 + 一个分片"。
    // - 测试缝：在 begin_assemble 成功之后、装配之前触发一次（生产为空）。
    // - 用于确定性复现"装配耗时超过 GC 宽限"（此窗口内跑 reclaimOrphans）与并发 complete 交错。
    if (m_fnTestCompleteBeforeAssemble) {
        auto fnHook = std::move(m_fnTestCompleteBeforeAssemble);
        m_fnTestCompleteBeforeAssemble = nullptr;
        fnHook();
    }
    const EngineResult resAssemble =
        assembleUploadToObject(strProjectId, state, /*u64Epoch=*/0, std::string());
    if (resAssemble.m_nStatus != 200) {
        return resAssemble;
    }
    // 完成经 complete_upload 条件命令（CAS 当前须为 ASSEMBLING）落 COMPLETE
    //
    // - 装配期间会话可能已被 expire_upload 置 EXPIRED，此时 CAS 拒绝；不得把 EXPIRED
    // 改回COMPLETE（核心不变量）。
    const auto optDone = proposeCompleteUpload(state);
    if (!optDone.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "完成状态未提交，写入未达多数派"}}}}};
    }
    if (!optDone->value("ok", false)) {
        const std::string strCode = stringOrEmpty(*optDone, "code");
        if (strCode == "session_not_found") {
            return {404, {{"error", {{"code", "not_found"}, {"message", "上传会话不存在"}}}}};
        }
        // - 装配期间会话被并发推进（典型：expire_upload 置 EXPIRED）。复核当前状态，
        // 复用与前面一致的语义回答（EXPIRED → 410；COMPLETE → 幂等 200）。
        const UploadState cur = loadUploadState(strProjectId, strUploadId);
        if (cur.m_strState == "EXPIRED") {
            return {410, {{"error", {{"code", "upload_expired"},
                                     {"message", "上传会话已过期"}}}}};
        }
        if (cur.m_strState == "COMPLETE") {
            return {200, {{"blob_id", cur.m_strBlobId},
                          {"size", cur.m_u64Size},
                          {"sha256", cur.m_strSha256},
                          {"state", "COMPLETE"}}};
        }
        return {409, {{"error", {{"code", "invalid_state"},
                                 {"message", "装配期间会话状态已变化"}}}}};
    }
    return {200, {{"blob_id", state.m_strBlobId},
                   {"size", state.m_u64Size},
                   {"sha256", state.m_strSha256},
                   {"state", "COMPLETE"}}};
}

// - complete 遇到 CAS 冲突时的状态复核（并发控制）：已 COMPLETE 且对象匹配
// → 幂等 200；仍 ASSEMBLING → 等待另一次装配收尾；EXPIRED → 410。
EngineResult DistributedEngine::resolveCompleteConflict(const std::string &strProjectId,
                                                        const std::string &strUploadId,
                                                        const UploadState &state) {
    if (state.m_strUploadId.empty()) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "上传会话不存在"}}}}};
    }
    if (state.m_strState == "COMPLETE") {
        return {200, {{"blob_id", state.m_strBlobId},
                       {"size", state.m_u64Size},
                       {"sha256", state.m_strSha256},
                       {"state", "COMPLETE"}}};
    }
    if (state.m_strState == "EXPIRED") {
        return {410, {{"error", {{"code", "upload_expired"}, {"message", "上传会话已过期"}}}}};
    }
    if (state.m_strState == "ASSEMBLING") {
        return waitForAssemblingOutcome(strProjectId, strUploadId, state);
    }
    // - 仍 OPEN（极端交错：begin_assemble 报冲突但会话又回到 OPEN，当前状态机没有该
    // 流转）：让客户端重试，不做隐式装配。
    return {409, {{"error", {{"code", "invalid_state"}, {"message", "会话状态正在变化，请重试"}}}}};
}

// - 装配进行中：短轮询会话状态，最多等待 kMaxWaitMs。装配成功 → 幂等 200；会话
// 变 EXPIRED → 410；超时仍 ASSEMBLING → 409（客户端可重试，重试不会重复装配）。
EngineResult DistributedEngine::waitForAssemblingOutcome(const std::string &strProjectId,
                                                         const std::string &strUploadId,
                                                         const UploadState &state) {
    constexpr int kMaxWaitMs = 2000;
    constexpr int kStepMs = 50;
    UploadState cur = state;
    for (int nWaited = 0; nWaited <= kMaxWaitMs; nWaited += kStepMs) {
        if (cur.m_strState == "COMPLETE") {
            return {200, {{"blob_id", cur.m_strBlobId},
                           {"size", cur.m_u64Size},
                           {"sha256", cur.m_strSha256},
                           {"state", "COMPLETE"}}};
        }
        if (cur.m_strState == "EXPIRED") {
            return {410, {{"error", {{"code", "upload_expired"},
                                     {"message", "上传会话已过期"}}}}};
        }
        if (nWaited >= kMaxWaitMs) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kStepMs));
        cur = loadUploadState(strProjectId, strUploadId);
        if (cur.m_strUploadId.empty()) {
            return {404, {{"error", {{"code", "not_found"}, {"message", "上传会话不存在"}}}}};
        }
    }
    return {409, {{"error", {{"code", "assembly_in_progress"},
                             {"message", "装配进行中，请稍后重试"}}}}};
}

// - Blob 读取

bool DistributedEngine::readObjectCached(const ObjectRecord &record, uint64_t u64Offset,
                                        uint64_t u64Length, ObjectReadCache &cache,
                                        std::string &strOut, BlobReadMode eReadMode) {
    // - 一次 Blob 读取失败只计一次：函数在首个无法满足的块处返回，
    // 不会按块重复计数。
    const auto fnUnavailable = []() {
        Metrics::instance().increment("sp_blobs_unavailable_total");
        return false;
    };
    if (u64Length == 0) {
        strOut.clear();
        return true;
    }
    if (u64Offset + u64Length > record.m_u64Size) {
        return false;
    }
    strOut.clear();
    strOut.reserve(static_cast<size_t>(u64Length));
    const uint64_t u64ChunkStart = u64Offset / kChunkSize;
    const uint64_t u64ChunkEnd = (u64Offset + u64Length - 1) / kChunkSize;
    for (uint64_t u64Chunk = u64ChunkStart; u64Chunk <= u64ChunkEnd; ++u64Chunk) {
        if (u64Chunk >= record.m_vChunks.size()) {
            return fnUnavailable();
        }
        const ChunkRef &ref = record.m_vChunks[static_cast<size_t>(u64Chunk)];
        const uint64_t u64ChunkOffset = u64Chunk * kChunkSize;
        const uint64_t u64From = u64Offset > u64ChunkOffset ? u64Offset - u64ChunkOffset : 0;
        const uint64_t u64To = std::min<uint64_t>(u64Length - strOut.size(),
                                                  ref.m_u64Length - u64From);
        // - 首次跨到本块：建立校验缓存（本地已验证句柄，或远端整块回退）。
        if (cache.m_u64ChunkIndex != u64Chunk) {
            cache.m_u64ChunkIndex = u64Chunk;
            // 三态打开：只有摘要不符才是真损坏、才隔离副本
            //
            // - 打开/读取失败（EMFILE、EIO、EACCES…）是瞬时资源/IO 故障；若也隔离，高并发耗尽 fd
            // 或一次瞬时 EIO 会把三节点的健康副本一起移进 trash/corrupt，repair 找不到源，7
            // 天后随保留期物理删除（违反"不自动删除业务数据"）。
            // - 此时只报错、保留副本，仍尝试远端回退。
            // - 声明长度进校验缓存键：同一文件被声明为不同长度是不同校验请求，不得互相命中。
            ChunkOpenResult resOpen =
                m_store->openVerifiedResult(ref.m_strChunkId, ref.m_u64Length);
            // - 结果用 unique_ptr 持有已验证句柄，缓存字段是 shared_ptr：移动转换。
            cache.m_spLocal = resOpen.m_upReader != nullptr
                                  ? std::make_shared<VerifiedChunkReader>(
                                        std::move(*resOpen.m_upReader))
                                  : nullptr;
            cache.m_strRemoteData.clear();
            const bool bMayPersistLocal = eReadMode == BlobReadMode::kNormal;
            if (cache.m_spLocal == nullptr) {
                // - 本地读不成（缺失/损坏/瞬时 IO）：都退回该 PG 的其它副本；但只有摘要
                // 不符才隔离本地副本。
                if (resOpen.m_eStatus == ChunkOpenStatus::kDigestMismatch &&
                    m_store->hasChunk(ref.m_strChunkId)) {
                    // 只读观察模式（反馈检查）不得把坏副本移离原位；仍计数与告警，
                    // 让运维知道该副本需要另行处理。
                    if (bMayPersistLocal) {
                        m_store->quarantineChunk(ref.m_strChunkId);
                    }
                    Metrics::instance().increment("sp_chunks_scrub_corrupt_total");
                    // - 摘要不符是 Blob 级完整性问题：巡检告警依赖该计数。
                    Metrics::instance().increment("sp_blobs_inconsistent_total");
                    logWarn(bMayPersistLocal ? "engine.read_chunk_corrupt"
                                             : "engine.read_chunk_corrupt_no_quarantine",
                            {{"chunk_id", ref.m_strChunkId}, {"node", m_config.m_strNodeId}});
                } else if (resOpen.m_eStatus == ChunkOpenStatus::kIoError) {
                    // - 瞬时 IO 故障：告警 + 指标，不隔离（副本仍在原位）。
                    Metrics::instance().increment("sp_chunks_read_io_error_total");
                    logWarn("engine.read_chunk_io_error",
                            {{"chunk_id", ref.m_strChunkId}, {"node", m_config.m_strNodeId},
                             {"error", resOpen.m_strError}});
                }
                bool bRestored = false;
                if (m_upRpcTransport != nullptr || m_fnTestRemoteRead != nullptr) {
                    // 副本集按块归属选取：chunk_id 是全局键、同一块可被不同 PG 的对象复用（§11）
                    //
                    // - 按对象 PG 回退会在 >3 节点部署上读到不含该块副本的组。
                    // - 三节点下每个 PG 都是全部节点，行为不变；块记录缺失时才退回对象 PG。
                    const auto optChunkRecord = m_meta->getChunk(ref.m_strChunkId);
                    const uint32_t u32PgId =
                        optChunkRecord.has_value()
                            ? optChunkRecord->m_u32PgId
                            : m_placement->pgForObject(record.m_strObjectId);
                    const auto vReadReplicas = optChunkRecord.has_value()
                        ? optChunkRecord->m_vReplicaNodes : m_placement->groupForPg(u32PgId).m_vReplicaNodes;
                    for (const std::string &strNode : vReadReplicas) {
                        if (strNode == m_config.m_strNodeId) {
                            continue;
                        }
                        const auto optRemote =
                            m_fnTestRemoteRead != nullptr
                                ? m_fnTestRemoteRead(strNode, ref.m_strChunkId, 0, ref.m_u64Length)
                                : m_upRpcTransport->readChunk(strNode, ref.m_strChunkId, 0,
                                                              ref.m_u64Length);
                        if (optRemote.has_value() && optRemote->size() == ref.m_u64Length &&
                            sha256Hex(*optRemote) == ref.m_strChunkId) {
                            cache.m_strRemoteData = *optRemote;
                            // - 用健康内容重建本地坏副本（best-effort）。代际取状态机里该块的
                            // 当前代际（文件标记必须与"这一代"对齐，否则删除核对会失配）。
                            // - 只读观察模式跳过重建：本次读取仍由远端内容满足，但不得在
                            // 本节点写入/覆盖任何副本。
                            if (bMayPersistLocal) {
                                const ChunkIoResult resRebuild = m_store->overwriteChunk(
                                    ref.m_strChunkId, ref.m_strChunkId,
                                    cache.m_strRemoteData.data(), cache.m_strRemoteData.size(),
                                    chunkGenerationOf(ref.m_strChunkId));
                                if (!resRebuild.m_bOk) {
                                    // 本次读取已由远端内容满足
                                    //
                                    // - 重建失败不改变结果；但必须可见：
                                    // 静默忽略会让"本地副本一直是坏的、每次读都回源"无人发现，
                                    // 磁盘/空间问题也就没有痕迹可查。
                                    Metrics::instance().increment("sp_chunks_rebuild_failed_total");
                                    logWarn("engine.read_chunk_rebuild_failed",
                                            {{"chunk_id", ref.m_strChunkId},
                                             {"node", m_config.m_strNodeId},
                                             {"error", resRebuild.m_strError}});
                                }
                            }
                            Metrics::instance().increment("sp_blobs_replica_fallback_total");
                            bRestored = true;
                            break;
                        }
                    }
                }
                if (!bRestored) {
                    return fnUnavailable();
                }
            }
        }
        if (cache.m_spLocal != nullptr) {
            // - 本地已验证句柄：从同一 inode 读取所需切片。
            std::string strSlice;
            if (!cache.m_spLocal->readRange(u64From, u64To, strSlice)) {
                return fnUnavailable();
            }
            strOut += strSlice;
        } else {
            if (u64From > cache.m_strRemoteData.size() ||
                u64To > cache.m_strRemoteData.size() - u64From) {
                return fnUnavailable();
            }
            strOut.append(cache.m_strRemoteData, static_cast<size_t>(u64From),
                          static_cast<size_t>(u64To));
        }
    }
    if (strOut.size() != u64Length) {
        return fnUnavailable();
    }
    return true;
}

bool DistributedEngine::readObjectLocal(const ObjectRecord &record, uint64_t u64Offset,
                                       uint64_t u64Length, std::string &strOut,
                                       BlobReadMode eReadMode) {
    ObjectReadCache cache;
    return readObjectCached(record, u64Offset, u64Length, cache, strOut, eReadMode);
}

// 读取整个已提交 Blob（标注索引/JSONL 等小对象）
//
// - 不存在、跨项目或未提交返回 false。
// - u64MaxBytes > 0 时先比大小再读正文：预览索引位于能力/草稿/媒体等热路径且此前无上限，
// 超限返回false 并置 *pbTooLarge=true，绝不把超大对象读进内存。
bool DistributedEngine::readBlobFromMetadata(const std::string &strProjectId,
                                             const std::string &strBlobId, std::string &strData,
                                             uint64_t u64MaxBytes, bool *pbTooLarge,
                                             BlobReadMode eReadMode) {
    if (pbTooLarge != nullptr) {
        *pbTooLarge = false;
    }
    const auto optRecord = m_meta->getObject(strBlobId);
    if (!optRecord.has_value() || optRecord->m_strTenant != strProjectId ||
        optRecord->m_eState != ObjectState::kCommitted) {
        return false;
    }
    if (u64MaxBytes > 0 && optRecord->m_u64Size > u64MaxBytes) {
        if (pbTooLarge != nullptr) {
            *pbTooLarge = true;
        }
        return false;
    }
    if (optRecord->m_u64Size == 0) {
        strData.clear();
        return true;
    }
    return readObjectLocal(*optRecord, 0, optRecord->m_u64Size, strData, eReadMode);
}

EngineResult DistributedEngine::readBlob(const std::string &strProjectId,
                                         const std::string &strBlobId,
                                         const std::string &strRangeHeader,
                                         const std::string &strIfNoneMatch,
                                         const std::string &strIfRange, bool bHead) {
    if (strBlobId.size() < 4) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "Blob 标识不合法"}}}}};
    }
    const auto optRecord = m_meta->getObject(strBlobId);
    if (!optRecord.has_value() || optRecord->m_strTenant != strProjectId ||
        optRecord->m_eState != ObjectState::kCommitted) {
        return {404, {{"error", {{"code", "not_found"}, {"message", "Blob 不存在"}}}}};
    }
    const ObjectRecord &record = *optRecord;
    const std::string strEtag = "\"" + record.m_strSha256 + "\"";
    // 条件请求判定收敛在 common/range.h If-None-Match 支持 * / 列表 / 弱 ETag
    //
    // - If-Range 弱或不匹配时忽略 Range 返回全量。
    // - 曾在此处手写简单字符串比较，导致同一客户端换后端后 304/206/200 行为不一致。
    BlobResponsePlan plan;
    uint64_t u64Offset = 0;
    uint64_t u64Length = record.m_u64Size;
    int nStatus = 200;
    try {
        plan = planBlobResponse(strIfNoneMatch, strRangeHeader, strIfRange, record.m_u64Size,
                                strEtag, bHead);
    } catch (const Error &errorRange) {
        EngineResult resRange;
        resRange.m_nStatus = errorRange.m_nStatus;
        resRange.m_jsBody = {{"error", {{"code", errorRange.m_strCode},
                                         {"message", errorRange.what()}}}};
        if (errorRange.m_optHeader.has_value()) {
            resRange.m_vHeaders.push_back(*errorRange.m_optHeader);
        }
        return resRange;
    }
    if (plan.m_eResult == ConditionalResult::kNotModified) {
        EngineResult resNotModified;
        resNotModified.m_nStatus = 304;
        resNotModified.m_jsBody = Json();
        resNotModified.m_vHeaders.emplace_back("ETag", strEtag);
        return resNotModified;
    }
    u64Offset = plan.m_u64Offset;
    u64Length = plan.m_u64Length;
    nStatus = plan.m_eResult == ConditionalResult::kPartial ? 206 : 200;
    EngineResult resOut;
    resOut.m_nStatus = nStatus;
    resOut.m_jsBody = Json();
    resOut.m_vHeaders.emplace_back("Content-Type", "application/octet-stream");
    // - 头集合遵循 §7 兼容层契约：ETag 用于条件请求，Range 请求
    // 另带 Content-Range 与 206。
    resOut.m_vHeaders.emplace_back("Accept-Ranges", "bytes");
    resOut.m_vHeaders.emplace_back("ETag", strEtag);
    resOut.m_vHeaders.emplace_back("X-Content-SHA256", record.m_strSha256);
    if (nStatus == 206) {
        resOut.m_vHeaders.emplace_back(
            "Content-Range",
            "bytes " + std::to_string(u64Offset) + "-" +
                std::to_string(u64Offset + u64Length - 1) + "/" +
                std::to_string(record.m_u64Size));
    }
    // - HEAD 只需真实长度，不读正文（整段内容入内存会在并发大文件下耗尽进程内存）。
    if (bHead) {
        resOut.m_bHeadOnly = true;
        resOut.m_optChunkedLength = u64Length;
        return resOut;
    }
    // - GET：分块流式读取，峰值内存是接入层单块大小，与对象大小无关。
    resOut.m_optChunkedLength = u64Length;
    if (u64Length > 0) {
        const ObjectRecord recordRef = record;
        const uint64_t u64Base = u64Offset;
        auto spCache = std::make_shared<ObjectReadCache>();
        resOut.m_spChunked = std::make_shared<ObjectRangeBody>(
            [this, recordRef, u64Base, spCache](uint64_t u64Rel, uint64_t u64Size,
                                       std::string &strOutData) -> bool {
                return readObjectCached(recordRef, u64Base + u64Rel, u64Size, *spCache,
                                        strOutData);
            });
    }
    return resOut;
}

// - 内部：复制

std::optional<uint64_t> DistributedEngine::allocChunkGeneration(const std::string &strChunkId) {
    const auto optMap = allocChunkGenerations({strChunkId});
    if (!optMap.has_value()) {
        return std::nullopt;
    }
    const auto iterFound = optMap->find(strChunkId);
    if (iterFound == optMap->end()) {
        return std::nullopt;  // 非法 chunk_id：调用方按失败处理
    }
    return iterFound->second;
}

std::optional<uint64_t> DistributedEngine::revalidateChunkGeneration(
    const std::string &strChunkId, uint64_t u64Generation) {
    // - 判据以 max_gc 为界（§5.7）：只有"预约的那一代已被实际回收"才需要重新分配。
    // - 普通 alloc 推进的水位/现有记录不再使在途预约失效；正常路径零额外 Raft 往返
    // - 只有预约代际确实被 GC 回收过（迟到预约标记的文件可能已被删除）才重新分配一次。
    // - u64Generation == 0 保持历史/未分配旁路语义。
    if (m_meta != nullptr && u64Generation != 0 &&
        u64Generation <= m_meta->chunkMaxGcGeneration(strChunkId)) {
        return allocChunkGeneration(strChunkId);
    }
    return u64Generation;
}

DistributedEngine::PutChunkCommit DistributedEngine::parsePutChunkResult(
    const std::string &strResult, std::string *pstrRejectCode) {
    // - 只接受结构合法且 ok=true 的成功。缺字段、类型错、
    // 坏 JSON、未知失败、storage_failure 一律按提交失败，绝不推进对象可见性；尤其不能
    // 再把 `{}` 或缺 ok 的结果解释为成功（旧实现那样会把一次坏结果当成已提交）。只有
    // 明确的 reservation_stale 才走"重新分配代际重试"分支。
    Json js;
    try {
        js = parseJsonStrict(strResult, "put_chunk 结果");
    } catch (const std::exception &) {
        return PutChunkCommit::kFailed;  // 坏 JSON：不得当成功
    }
    if (!js.is_object() || !js.contains("ok") || !js["ok"].is_boolean()) {
        return PutChunkCommit::kFailed;  // 结构非法/缺 ok/ok 非布尔：按失败
    }
    if (js["ok"].get<bool>()) {
        return PutChunkCommit::kOk;
    }
    const auto iterCode = js.find("code");
    if (iterCode != js.end() && iterCode->is_string()) {
        const std::string strCode = iterCode->get<std::string>();
        if (strCode == "reservation_stale") {
            return PutChunkCommit::kStale;
        }
        if (strCode == "part_conflict" || strCode == "not_found" ||
            strCode == "invalid_state" || strCode == "invalid_request" ||
            strCode == "upload_expiry_unknown" || strCode == "cluster_version_too_old" ||
            strCode == "forbidden") {
            if (pstrRejectCode != nullptr) *pstrRejectCode = strCode;
            return PutChunkCommit::kUploadRejected;
        }
        // - 装配身份拒绝是业务拒绝（旧装配者已失去所有权）：分类出来让调用方立即
        // 停止装配并按 409/410 回答，而不是当成"未达多数派"重试、把同一份文件再写一遍。
        if (strCode == "assembly_not_assembling" || strCode == "assembly_epoch_mismatch" ||
            strCode == "assembly_lease_expired" || strCode == "upload_expired" ||
            strCode == "session_not_found" || strCode == "assembly_epoch_required" ||
            strCode == "assembly_protocol_disabled" ||
            strCode == "assembly_migration_required") {
            if (pstrRejectCode != nullptr) {
                *pstrRejectCode = strCode;
            }
            return PutChunkCommit::kAssemblyRejected;
        }
    }
    return PutChunkCommit::kFailed;
}

DistributedEngine::PutChunkCommit DistributedEngine::commitPutChunk(
    const ChunkRecord &chunk, const std::string &strChunkRefObjectId, int nChunkRefIndex,
    const ChunkWriteRequest *pRequest, std::string *pstrRejectCode) {
    // - 装配路径提交 put_chunk_v3（带 project/upload/epoch/now_ms）：块记录、装配块引用
    // 与反向索引仍由同一次 apply / 同一个 WriteBatch 落盘，只是多了一层所有权复核。
    const bool bAssembly = pRequest != nullptr && !pRequest->m_strAssemblyProjectId.empty() &&
                           !pRequest->m_strAssemblyUploadId.empty();
    const auto optResult =
        bAssembly ? commit(cmd::encodePutChunkV3(chunk, strChunkRefObjectId, nChunkRefIndex,
                                                 pRequest->m_strAssemblyProjectId,
                                                 pRequest->m_strAssemblyUploadId,
                                                 pRequest->m_u64AssemblyEpoch,
                                                 pRequest->m_i64AssemblyNowMs))
                  : commit(cmd::encodePutChunk(chunk, strChunkRefObjectId, nChunkRefIndex,
                                                pRequest != nullptr ? pRequest->m_strUploadProjectId
                                                                    : std::string(),
                                                pRequest != nullptr ? pRequest->m_strUploadId
                                                                    : std::string(),
                                                pRequest != nullptr ? pRequest->m_nUploadPartNumber
                                                                    : -1));
    if (!optResult.has_value()) {
        return PutChunkCommit::kFailed;  // 未达多数派
    }
    return parsePutChunkResult(*optResult, pstrRejectCode);
}

DistributedEngine::ChunkWriteResult DistributedEngine::writeChunkWithReservationRetry(
    const ChunkWriteRequest &input) {
    ChunkWriteRequest request = input;
    const Json jsPlacement = placementState();
    const uint64_t u64PlacementEpoch = jsPlacement.value("epoch", 0ULL);
    if (u64PlacementEpoch != 0) {
        // - 内容寻址块可以被不同 PG 的对象复用，重传沿用该块的权威归属。
        if (const auto optExisting = m_meta->getChunk(request.m_strChunkId); optExisting.has_value()) {
            request.m_u32PgId = optExisting->m_u32PgId;
            request.m_vReplicas = optExisting->m_vReplicaNodes;
        }
    }
    // - 副本集是集合，不是序列：groupForPg 按 Rendezvous 权重排序返回，调用方按自己的
    // 顺序给出同一组节点时不能因此被判 kNotDurable。迁移/写入门控只关心"是不是这一组"。
    std::vector<std::string> vRequestReplicas = request.m_vReplicas;
    std::vector<std::string> vPlacementReplicas =
        m_placement->groupForPg(request.m_u32PgId).m_vReplicaNodes;
    std::sort(vRequestReplicas.begin(), vRequestReplicas.end());
    std::sort(vPlacementReplicas.begin(), vPlacementReplicas.end());
    // PLANNING 是自动 Placement 的权威写暂停；与 apply 侧的拒绝同义，避免先写文件再被拒。
    const std::string strPlacementState = jsPlacement.value("state", "IDLE");
    if (strPlacementState == "RUNNING" || strPlacementState == "PLANNING" ||
        vRequestReplicas != vPlacementReplicas) {
        ChunkWriteResult result;
        result.m_eOutcome = ChunkWriteOutcome::kNotDurable;
        return result;
    }
    // §5.7：判据收窄为 max_gc 后
    //
    // - 普通 alloc 不再使在途预约失效；只有 "预约那一代已被实际 GC
    // 回收"（迟到删除可能已清掉那份文件）才返回kStale。
    // - 届时做有上限的"重新分配→重写文件→重新提交"重试；用尽后返回可区分的 kGenerationStale。
    constexpr int kMaxAttempts = 3;
    for (int nAttempt = 0; nAttempt < kMaxAttempts; ++nAttempt) {
        // - 首次尝试用调用方预先分配的预约（批量 alloc 已在外部摊薄过往返）；后续重试
        // 或首次未携带时，现分配一个新预约（alloc 取 floor+1，故必不小于旧值）。
        uint64_t u64Generation = 0;
        if (nAttempt == 0 && request.m_u64Reservation != 0) {
            u64Generation = request.m_u64Reservation;
        } else {
            const auto optGeneration = allocChunkGeneration(request.m_strChunkId);
            if (!optGeneration.has_value()) {
                ChunkWriteResult res;
                res.m_eOutcome = ChunkWriteOutcome::kNotDurable;
                return res;  // 分配未提交：确属多数派不可用
            }
            u64Generation = *optGeneration;
        }
        // - 写文件前用 max_gc 复核（避免用已被回收的代际标记文件）。确被回收则重新分配。
        const auto optRevalidated = revalidateChunkGeneration(request.m_strChunkId, u64Generation);
        if (!optRevalidated.has_value()) {
            ChunkWriteResult res;
            res.m_eOutcome = ChunkWriteOutcome::kNotDurable;
            return res;
        }
        u64Generation = *optRevalidated;
        // 接入节点不在该对象的 PG 副本集时
        //
        // - 不写自己的 committed 块文件；那会形成永远不被回收的游离副本（3 节点集群每个 PG
        // 都含全部节点，故基线不触发）。
        // - 此时只经 RPC 复制到真实 PG 目标，durable 只计这些目标；不伪造本地确认、
        // 不把接入节点加进副本列表。
        const bool bLocalInSet =
            std::find(request.m_vReplicas.begin(), request.m_vReplicas.end(),
                      m_config.m_strNodeId) != request.m_vReplicas.end();
        // 容量保护：实际新增字节前取得在途写入预约
        //
        // - 复用完整同内容文件（本地已有该块）不新增字节，不需要预约。
        // - 预约 RAII 在整个复制+提交期间持有，失败即返回 507 语义结果。
        ChunkStore::WriteReserve reserveLocal;
        if (bLocalInSet) {
            const bool bReuseExisting = m_store->hasChunk(request.m_strChunkId);
            if (!bReuseExisting) {
                try {
                    reserveLocal = m_store->reserveForWrite(request.m_u64Length);
                } catch (const std::exception &) {
                    ChunkWriteResult res;
                    res.m_eOutcome = ChunkWriteOutcome::kInsufficientStorage;
                    res.m_strError = "容量不足：写入前可用空间低于阈值";
                    return res;
                }
            }
            // - 主副本落盘（带代际标记）。测试缝仅覆盖结果，不改真实写入路径。
            const ChunkIoResult resLocal =
                m_optTestLocalWriteResult.has_value()
                    ? *m_optTestLocalWriteResult
                    : m_store->writeChunk(request.m_strObjectId, request.m_strChunkId,
                                          request.m_pData, request.m_u64Length, u64Generation);
            if (!resLocal.m_bOk) {
                ChunkWriteResult res;
                // ENOSPC/EDQUOT 已由 fsutil 映射为稳定的 insufficient_storage 错误码按码分类即可
                //
                // - 绝不匹配错误文本；文案会漂移，也会把含"空间/容量"字样的普通 IO
                // 故障误判成"等待容量恢复"。
                if (resLocal.m_strCode == sp::errcode::kInsufficientStorage) {
                    res.m_eOutcome = ChunkWriteOutcome::kInsufficientStorage;
                } else {
                    res.m_eOutcome = ChunkWriteOutcome::kStorageError;
                }
                res.m_strError = resLocal.m_strError;
                return res;
            }
        }
        // - 复制到从副本（阈值按副本集大小缩放；单节点 1 份即成功）。接入节点不在副本集时
        // 本地不计入，只有真实 PG 目标达到门槛才算 durable。
        const int nRequired =
            std::min(kMinDurableReplicas, static_cast<int>(request.m_vReplicas.size()));
        const ReplicaCopyResult copyResult = replicateChunk(
            request.m_strChunkId, u64Generation, request.m_pData, request.m_u64Length,
            request.m_vReplicas);
        if (copyResult.m_nDurable < std::max(1, nRequired)) {
            ChunkWriteResult res;
            // - 未达写门槛：区分"副本容量不足"（507，等待容量恢复）与"副本不可达/其它"
            // （503，可重试）。无容量拒绝才归 503。
            res.m_eOutcome = copyResult.m_bCapacityRejected ? ChunkWriteOutcome::kInsufficientStorage
                                                            : ChunkWriteOutcome::kNotDurable;
            return res;
        }
        // - 故障注入点：块已 durable（本地+副本）、带好代际标记，但块元数据尚未提交。
        failpoint("chunk_durable_before_put_chunk");
        // - 测试缝：在"复核后、提交前"的窗口内执行一次（生产为空）。用于确定复现
        // "提交时预约已被并发 alloc 抬高"的交错。
        if (m_fnTestChunkWriteBeforeCommit) {
            auto fnHook = std::move(m_fnTestChunkWriteBeforeCommit);
            m_fnTestChunkWriteBeforeCommit = nullptr;
            fnHook();
        }
        // - 提交块元数据，携带写文件预约代际（apply 会复核下界）。
        ChunkRecord chunk;
        chunk.m_strChunkId = request.m_strChunkId;
        chunk.m_u64Length = request.m_u64Length;
        chunk.m_strSha256 = request.m_strChunkId;
        chunk.m_u32PgId = request.m_u32PgId;
        chunk.m_nDesiredReplicas = kReplicaCount;
        chunk.m_i64CreatedAtMs = epochMsNow();
        chunk.m_vReplicaNodes = request.m_vReplicas;
        chunk.m_u64PlacementEpoch = u64PlacementEpoch;
        chunk.m_u64Reservation = u64Generation;
        std::string strRejectCode;
        const PutChunkCommit eCommit = commitPutChunk(chunk, request.m_strChunkRefObjectId,
                                                      request.m_nChunkRefIndex, &request,
                                                      &strRejectCode);
        if (eCommit == PutChunkCommit::kOk) {
            ChunkWriteResult res;
            res.m_eOutcome = ChunkWriteOutcome::kOk;
            res.m_u64Generation = u64Generation;
            return res;
        }
        if (eCommit == PutChunkCommit::kAssemblyRejected ||
            eCommit == PutChunkCommit::kUploadRejected) {
            // - 所有权已丢失：立即停手，不再重试（重试只会重复写文件与多数派）。
            ChunkWriteResult res;
            res.m_eOutcome = request.m_nUploadPartNumber >= 0
                ? ChunkWriteOutcome::kUploadRejected : ChunkWriteOutcome::kAssemblyRejected;
            res.m_strRejectCode = strRejectCode;
            return res;
        }
        if (eCommit == PutChunkCommit::kFailed) {
            ChunkWriteResult res;
            res.m_eOutcome = ChunkWriteOutcome::kNotDurable;
            return res;
        }
        // - kStale：预约被并发 alloc（或 GC）超越。重新分配后重试；文件已落盘但记录未提交，
        // 属无害残留（孤儿块由 GC 回收），不会对象可见性。
    }
    ChunkWriteResult res;
    res.m_eOutcome = ChunkWriteOutcome::kGenerationStale;
    logWarn("engine.chunk_generation_conflict_giveup",
            {{"chunk_id", request.m_strChunkId}, {"attempts", kMaxAttempts}});
    return res;
}

uint64_t DistributedEngine::chunkGenerationOf(const std::string &strChunkId) {
    const auto optChunk = m_meta->getChunk(strChunkId);
    return optChunk.has_value() ? optChunk->m_u64Generation : 0;
}

std::optional<std::map<std::string, uint64_t>> DistributedEngine::allocChunkGenerations(
    const std::vector<std::string> &vChunkIds) {
    if (vChunkIds.empty()) {
        return std::map<std::string, uint64_t>();
    }
    const auto optResult = commit(cmd::encodeAllocChunkGenerations(vChunkIds));
    if (!optResult.has_value()) {
        return std::nullopt;  // 未达多数派：调用方不得继续写文件（否则文件没有代际标记）
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "alloc_chunk_generations 结果");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    std::map<std::string, uint64_t> mapOut;
    if (jsApply.contains("generations") && jsApply["generations"].is_object()) {
        for (const auto &[strChunkId, jsGeneration] : jsApply["generations"].items()) {
            mapOut[strChunkId] = jsGeneration.get<uint64_t>();
        }
    }
    return mapOut;
}

DistributedEngine::ReplicaCopyResult DistributedEngine::replicateChunk(
    const std::string &strChunkId, uint64_t u64Generation, const char *pData, uint64_t u64Length,
    const std::vector<std::string> &vReplicas) {
    // - 原 strObjectId/u32Index/bLastChunk 三个死参数已删除
    // （接收端从不读取，此处也仅 (void) 丢弃），调用点已同步更新。
    ReplicaCopyResult result;
    // 只统计该 PG 实际副本集内的 durable 副本
    //
    // - 接入节点可能不属于本对象的 PG（网关会把写请求发给任一节点），
    // 此时它本地落下的文件是游离副本，不能计入写确认；否则两副本即可提交的对象会在只剩一份真实PG
    // 副本时被报告为已满足多数派。
    const bool bLocalInSet =
        std::find(vReplicas.begin(), vReplicas.end(), m_config.m_strNodeId) != vReplicas.end();
    if (bLocalInSet && m_store != nullptr && m_store->hasChunk(strChunkId)) {
        ++result.m_nDurable;  // 主副本已落盘且属于该 PG
    }
    // 并行发起副本写入：写延迟 = max(副本) 而非 Σ(副本)
    //
    // - 本函数等待全部副本而不是"达到门槛即返回"：pData的所有权在调用方，
    // 返回后调用方会复用/释放该缓冲，遗留线程再读就是悬垂访问。
    // - 要做到达标即返回，必须先把块数据交给共享所有权（见 的装配内存/所有权待办），
    // 不在本步强行引入。
    struct ReplicaOutcome {
        std::string m_strNode;
        ReplicaWriteStatus m_eStatus = ReplicaWriteStatus::kUnavailable;
        bool m_bAttempted = false;
    };
    std::vector<ReplicaOutcome> vOutcomes;
    vOutcomes.reserve(vReplicas.size());
    for (const std::string &strNode : vReplicas) {
        ReplicaOutcome outcome;
        outcome.m_strNode = strNode;
        // - 主副本已在上方计入；未接线（无节点 RPC）时视为副本不可用（不影响单节点）。
        outcome.m_bAttempted =
            strNode != m_config.m_strNodeId && m_config.m_pWriteChunk != nullptr;
        vOutcomes.push_back(std::move(outcome));
    }
    {
        // - 每个副本一个发送线程：块写入是低频、大载荷路径（相对日志复制），按调用
        // 建线程换来 Σ→max 的延迟收益；线程数随"并发写请求数 × 副本数"有界。
        std::vector<std::thread> vThreads;
        for (ReplicaOutcome &outcome : vOutcomes) {
            if (!outcome.m_bAttempted) {
                continue;
            }
            vThreads.emplace_back([this, &outcome, &strChunkId, u64Generation, pData,
                                   u64Length] {
                // - 每个副本各自计时：写延迟 = Σ 副本还是 max(副本) 由这条直方图判定，
                // 聚合值做不到按 peer 定位慢节点。
                const auto tpReplicaStart = std::chrono::steady_clock::now();
                outcome.m_eStatus = m_config.m_pWriteChunk(
                    outcome.m_strNode, strChunkId, u64Generation, pData, u64Length);
                Metrics::instance().observeHistogram(
                    "sp_raft_replica_write_duration_seconds",
                    "peer=\"" + outcome.m_strNode + "\"",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                  tpReplicaStart)
                        .count());
            });
        }
        for (std::thread &thread : vThreads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }
    for (ReplicaOutcome &outcome : vOutcomes) {
        if (!outcome.m_bAttempted) {
            continue;
        }
        if (outcome.m_eStatus == ReplicaWriteStatus::kDurable) {
            ++result.m_nDurable;
        } else if (outcome.m_eStatus == ReplicaWriteStatus::kInsufficientStorage) {
            // - 目标节点容量不足：记录以便最终 HTTP 在有不可达副本时区分为 507。
            result.m_bCapacityRejected = true;
            Metrics::instance().incrementLabeled(
                "sp_raft_replica_write_failed_total",
                "peer=\"" + outcome.m_strNode + "\",reason=\"capacity\"");
        } else {
            Metrics::instance().incrementLabeled(
                "sp_raft_replica_write_failed_total",
                "peer=\"" + outcome.m_strNode + "\",reason=\"unavailable\"");
        }
    }
    return result;
}

EngineResult DistributedEngine::collectMetrics() {
    EngineResult result;
    int64_t i64Sampled = 0;
    {
        std::lock_guard<std::mutex> lkMetrics(m_mtxStorageMetrics);
        result = m_resStorageMetrics;
        i64Sampled = m_i64StorageMetricsSampleSteadyMs;
    }
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t i64Age = i64Sampled > 0 ? std::max<int64_t>(0, i64Now - i64Sampled) : -1;
    result.m_jsBody["sample_age_ms"] = i64Age;
    if (i64Age < 0 || i64Age > static_cast<int64_t>(m_config.m_nMetricsRefreshSeconds) * 3000) {
        result.m_jsBody["staging_bytes"] = nullptr;
        result.m_jsBody["staging_files"] = nullptr;
    }
    // - Raft 运行水位仍即时读取；目录和任务扫描只由后台采样线程执行。
    const uint64_t u64Commit = m_raft != nullptr ? m_raft->commitIndex() : 0;
    const uint64_t u64Applied = m_raft != nullptr ? m_raft->appliedIndex() : 0;
    result.m_jsBody["commit_index"] = u64Commit;
    result.m_jsBody["applied_index"] = u64Applied;
    result.m_jsBody["apply_lag"] = u64Commit > u64Applied ? u64Commit - u64Applied : 0;
    result.m_jsBody["write_budget_reserved_bytes"] = m_store != nullptr ? m_store->reservedWriteBytes() : uint64_t{0};
    result.m_jsBody["term"] = m_raft != nullptr ? m_raft->currentTerm() : 0;
    result.m_jsBody["role"] = m_raft == nullptr ? "stopped" :
        (m_raft->isLeader() ? "leader" : (m_raft->leaderId().empty() ? "no-leader" : "follower"));
    return result;
}

void DistributedEngine::storageMetricsLoop() {
    while (m_bRunning.load()) {
        try {
            EngineResult result = sampleStorageMetrics();
            result.m_jsBody["sampled_at_ms"] = epochMsNow();
            std::lock_guard<std::mutex> lkMetrics(m_mtxStorageMetrics);
            m_resStorageMetrics = std::move(result);
            m_i64StorageMetricsSampleSteadyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        } catch (const std::exception &errorSample) {
            // - 失败立即发布未知；不能把旧容量样本继续当成当前采样成功。
            {
                std::lock_guard<std::mutex> lkMetrics(m_mtxStorageMetrics);
                m_resStorageMetrics = EngineResult{200, {{"staging_bytes", nullptr}, {"staging_files", nullptr},
                                                        {"sampled_at_ms", 0}}};
                m_i64StorageMetricsSampleSteadyMs = 0;
            }
            logWarn("engine.metrics_sample_failed", {{"error", errorSample.what()}});
        }
        for (int nTick = 0; nTick < m_config.m_nMetricsRefreshSeconds * 10 && m_bRunning.load(); ++nTick) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

EngineResult DistributedEngine::sampleStorageMetrics() {
    // - 引擎侧可观测性：Raft 角色/任期/提交与已应用索引（apply lag = 差距）、
    // staging 残留与修复限速等。接入层负责叠加磁盘水位与全局计数器。
    const uint64_t u64Commit = m_raft != nullptr ? m_raft->commitIndex() : 0;
    const uint64_t u64Applied = m_raft != nullptr ? m_raft->appliedIndex() : 0;
    const std::string strRole = m_raft == nullptr
                                    ? "stopped"
                                    : (m_raft->isLeader() ? "leader"
                                                          : (m_raft->leaderId().empty() ? "no-leader"
                                                                                        : "follower"));
    // - 快照发送与装配的在途量：容量规划与 /的量化输入。快照两项直接读
    // Raft 内部计数；装配两项由装配路径维护（见 engine_adminqueue.cpp 的 RAII 计数）。
    if (m_raft != nullptr) {
        Metrics::instance().setGauge(
            "sp_raft_snapshot_send_inflight",
            static_cast<int64_t>(m_raft->snapshotInFlightCount()));
        Metrics::instance().setGauge(
            "sp_raft_snapshot_send_queue_depth",
            static_cast<int64_t>(m_raft->snapshotQueueDepth()));
    }
    Metrics::instance().setGauge("sp_upload_assembly_inflight", m_nAssemblyInflight.load());
    Metrics::instance().setGauge(
        "sp_upload_assembly_bytes",
        static_cast<int64_t>(m_u64AssemblyBytes.load()));
    // 已应用的最高命令版本（§5.8.5/§5.9.2）运维回滚 checklist“确认状态机持久化的最高 cv ≤
    // 回滚目标版本”的判据
    //
    // - 缺键（旧 v2 快照/尚无命令）按基线 cv=1。
    // - 以持续 gauge 发布（对齐 sp_apply_halted/sp_failpoints_enabled 惯例），与现有 raft
    // 指标同处。
    const uint64_t u64MaxCommandVersion = m_meta != nullptr ? m_meta->maxCommandVersion()
                                                            : cmd::kCommandVersionBaseline;
    Metrics::instance().setGauge("sp_commands_max_version",
                                 static_cast<int64_t>(u64MaxCommandVersion));
    // 观测：pending 任务数量与最老任务年龄
    //
    // - 查询失败不得报 0；置 NaN 并把失败计入有界计数器，让"读不到"与"没有积压"在 Prometheus
    // 上可区分（NaN 不满足任何大于阈值的比较，不会被误读成健康）。
    // - 不加 chunk/node 标签：这是节点级总量。
    // - 未知删除时刻（旧单块删除的 deleted_at_ms=0、或坏任务值）计入任务数量，
    // 但不参与年龄统计（否则会算出"从1970 年起"的假年龄）；另以有界的未知时间 gauge 告警。
    if (m_meta != nullptr) {
        uint64_t u64PendingCount = 0;
        bool bPendingScanOk = true;
        std::string strAfterPending;
        bool bPendingDone = false;
        size_t nPendingPages = 0;
        int64_t i64OldestAgeSeconds = 0;
        bool bHasKnownTime = false;
        int64_t i64UnknownTimeTasks = 0;
        const int64_t i64NowMs = epochMsNow();
        while (!bPendingDone) {
            if (++nPendingPages > 1024) {
                // - 指标抓取不能因为异常大的 pending 前缀无限占用 HTTP 线程；达到
                // 约 262k 条的有界预算后按“未知”发布，维护循环仍负责完整处理。
                bPendingScanOk = false;
                break;
            }
            const MetaState::ScanPage page =
                m_meta->scanChunkGcPendingFrom(strAfterPending, 256);
            if (page.m_bError) {
                bPendingScanOk = false;
                break;
            }
            for (const MetaState::RawEntry &entry : page.m_vEntries) {
                strAfterPending = entry.m_strKey;
                ++u64PendingCount;
                const auto optTask = decodeChunkGcTaskValue(entry.m_strValue);
                if (!optTask.has_value() || optTask->m_i64DeletedAtMs <= 0) {
                    ++i64UnknownTimeTasks;
                    continue;
                }
                const int64_t i64AgeMs = i64NowMs > optTask->m_i64DeletedAtMs
                                             ? i64NowMs - optTask->m_i64DeletedAtMs
                                             : 0;
                const int64_t i64AgeSeconds = i64AgeMs / 1000;
                if (!bHasKnownTime || i64AgeSeconds > i64OldestAgeSeconds) {
                    i64OldestAgeSeconds = i64AgeSeconds;
                }
                bHasKnownTime = true;
            }
            if (!page.m_bTruncated || page.m_vEntries.empty()) {
                bPendingDone = true;
            }
        }
        if (bPendingScanOk) {
            Metrics::instance().setGauge("sp_chunk_gc_pending_tasks",
                                         static_cast<int64_t>(u64PendingCount));
            Metrics::instance().setGauge("sp_chunk_gc_pending_unknown_time_tasks",
                                         i64UnknownTimeTasks);
            if (u64PendingCount > 0 && !bHasKnownTime) {
                // - 有积压但全部任务时间未知：年龄未知，不是 0 岁。
                Metrics::instance().setGaugeDouble(
                    "sp_chunk_gc_oldest_pending_age_seconds", std::nan(""));
            } else {
                Metrics::instance().setGaugeDouble(
                    "sp_chunk_gc_oldest_pending_age_seconds",
                    static_cast<double>(i64OldestAgeSeconds));
            }
        } else {
            Metrics::instance().setGaugeDouble("sp_chunk_gc_pending_tasks", std::nan(""));
            Metrics::instance().setGaugeDouble("sp_chunk_gc_oldest_pending_age_seconds",
                                               std::nan(""));
            Metrics::instance().increment("sp_chunk_gc_pending_query_failures_total");
        }
        // 回填核对：未迁移墓碑数是"回填是否真的把存量墓碑都变成任务"的唯一证据
        //
        // - 它只在一次全量扫描结束后更新（不在每次抓取时全量扫描，避免抓取路径退化成全库扫描）
        // 从未核对过报NaN 而不是 0；"没核对"不等于"没有剩余"。
        {
            std::lock_guard<std::mutex> lkBackfill(m_mtxChunkGcBackfillMetrics);
            if (m_bChunkGcBackfillReconciled) {
                Metrics::instance().setGauge(
                    "sp_chunk_gc_backfill_remaining_tombstones",
                    static_cast<int64_t>(m_u64ChunkGcBackfillRemaining));
                Metrics::instance().setGauge(
                    "sp_chunk_gc_unrepresentable_tombstones",
                    static_cast<int64_t>(m_u64ChunkGcBackfillUnrepresentable));
            } else {
                Metrics::instance().setGaugeDouble(
                    "sp_chunk_gc_backfill_remaining_tombstones", std::nan(""));
                Metrics::instance().setGaugeDouble(
                    "sp_chunk_gc_unrepresentable_tombstones", std::nan(""));
            }
        }
    }
    // - staging 字节总量（D5）：采集失败时为 null，绝不返回 0 或旧值；API 据此输出
    // Prometheus NaN 并计入采集错误计数。目录不存在是 0（stagingBytes 内部处理）。
    Json jsStagingBytes = 0ULL;
    if (m_store != nullptr) {
        try {
            jsStagingBytes = m_store->stagingBytes();
        } catch (const std::exception &errorStaging) {
            logWarn("engine.staging_bytes_scan_failed", {{"error", errorStaging.what()}});
            jsStagingBytes = nullptr;
        }
    }
    const Json jsPlacement = placementState();
    Metrics::instance().setGauge("sp_placement_epoch", static_cast<int64_t>(jsPlacement.value("epoch", 0ULL)));
    Metrics::instance().setGauge("sp_placement_migration_running", (jsPlacement.value("state", "IDLE") == "RUNNING" || jsPlacement.value("state", "IDLE") == "RETIRING") ? 1 : 0);
    Metrics::instance().setGauge("sp_placement_migration_processed", static_cast<int64_t>(jsPlacement.value("processed", 0ULL)));
    // 自动 Placement 的可观测面：planning/running 是状态布尔 gauge；生效带宽来自持久化
    // 自动标记。默认 budget=0 时不会出现 PLANNING，手动迁移只体现在既有 gauge 上。
    const std::string strPlacementState = jsPlacement.value("state", "IDLE");
    const bool bAuto = jsPlacement.value("auto", false);
    Metrics::instance().setGauge("sp_placement_auto_planning",
                                 (strPlacementState == "PLANNING" && bAuto) ? 1 : 0);
    Metrics::instance().setGauge("sp_placement_auto_running",
                                 (strPlacementState == "RUNNING" && bAuto) ? 1 : 0);
    Metrics::instance().setGauge(
        "sp_placement_auto_effective_bandwidth_bytes_per_sec",
        static_cast<int64_t>(jsPlacement.value("auto_effective_bandwidth_bytes_per_sec", 0ULL)));
    return {200,
            {{"placement", jsPlacement},
             {"role", strRole},
             {"term", m_raft != nullptr ? m_raft->currentTerm() : 0ULL},
             {"commit_index", u64Commit},
             {"applied_index", u64Applied},
             {"apply_lag", u64Commit > u64Applied ? u64Commit - u64Applied : 0ULL},
             {"nodes", m_config.m_vClusterNodes.size()},
             {"staging_files", m_store != nullptr ? m_store->stagingFileCount() : 0ULL},
             {"staging_bytes", jsStagingBytes},
             {"max_command_version", u64MaxCommandVersion}}};
}

int DistributedEngine::recoverExpiredLeases(int nLimit) {
    // §4.1：RUNNING 任务租约到期且 Worker 未续租 → attempts 未用尽则重排 QUEUED
    //
    // - 用尽则置 FAILED。
    // - 经 Raft 提交，保证所有节点对任务归属的判定一致。
    // - 本任务会提交 Raft 命令，必须与 sweepIdempotency 一样只在 Leader 上跑（门控条件逐字一致）。
    // - 否则每个节点都扫、都提交针对同一任务的回收：
    // 两节点先后提交同一对象/任务的删除即触发重放路径，历史上正好暴露 apply
    // 不幂等导致lastApplied 停住、全集群不可写。
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return 0;
    }
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    int nRecovered = 0;
    // §5.2.3：按键分页读取转换任务
    //
    // - 单页有界；回收裁决仍由 applyTransitionConversion 内的 CAS 保证，语义不变。
    // - 索引缺失/重建期间也直接扫主记录，避免为了维持索引回退而一次性物化整个任务族。
    std::string strAfterKey;
    bool bScanDone = false;
    size_t nScanPages = 0;
    while (!bScanDone && nRecovered < nLimit) {
        if (++nScanPages > 1024) {
            logWarn("engine.conversion_lease_scan_budget_exhausted",
                    {{"node_id", m_config.m_strNodeId}});
            break;
        }
        const MetaState::ScanPage page = m_meta->scanConversionRecordsFrom(strAfterKey, 256);
        if (page.m_bError) {
            logWarn("engine.conversion_lease_scan_failed", {{"node_id", m_config.m_strNodeId}});
            break;
        }
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            strAfterKey = entry.m_strKey;
        const std::string strRaw = entry.m_strValue;
        Json js;
        try {
            js = parseJsonStrict(strRaw, "task");
        } catch (const std::exception &) {
            continue;
        }
        if (stringOrEmpty(js, "state") != "RUNNING") {
            continue;  // 键扫描已排除大量非 RUNNING 任务；此处仍需复核状态
        }
        if (js.value("lease_expires_ms", int64_t{0}) > i64Now) {
            continue;
        }
        // - 回收快照：快照里的租约与持有者随命令携带，apply 内做 CAS，
        // 避免扫描到提交之间持有者续租后旧快照覆盖新状态。
        const int64_t i64SnapshotLease = js.value("lease_expires_ms", int64_t{0});
        const std::string strSnapshotWorker = stringOrEmpty(js, "worker_id");
        const std::string strTaskId = stringOrEmpty(js, "task_id");
        const int nAttempts = js.value("attempts", 0);
        if (js.value("cancel_requested", false)) {
            // 已请求取消：租约到期即终态 CANCELED（取消语义优先于重排/失败）
            //
            // - §9：这里的读只决定命令形态，不决定终态；apply 会以当前记录的 cancel_requested
            // 复核（快照到apply 之间提交的取消同样推进 CANCELED，不会被重新排队），
            // 两处的记录形状一致。
            js["state"] = "CANCELED";
            js["lease_expires_ms"] = 0;
            js["completed_at"] = nowRfc3339();
        } else if (nAttempts < m_config.m_nConversionMaxAttempts) {
            // - 未用尽：重新排队，清空 worker 与租约，等待下一个 Worker 领取。
            js["state"] = "QUEUED";
            js["worker_id"] = "";
            js["progress"] = 0;
            js["lease_expires_ms"] = 0;
            js["started_at"] = nullptr;
        } else {
            // - 用尽：置 FAILED，附可读原因。
            js["state"] = "FAILED";
            js["lease_expires_ms"] = 0;
            js["error"] = "租约到期且尝试次数已用尽";
            js["completed_at"] = nowRfc3339();
        }
        // - 归属以任务主记录为准。
        const std::string strProjectId = stringOrEmpty(js, "project_id");
        std::string strUseProject = strProjectId;
        if (strUseProject.empty()) {
            continue;
        }
        // - 命令携带 Leader 取得的 now_ms，apply 内要求状态机记录的租约确已到期
        // （lease_expires_ms <= now_ms）才回收，防止墙钟偏快的节点回收仍有效的租约。
        const auto optPropose = commit(cmd::encodeTransitionConversion(
            strUseProject, strTaskId, dumpJson(js), true, i64SnapshotLease, strSnapshotWorker,
            i64Now));
        if (!optPropose.has_value()) {
            continue;  // 多数派不可用：本轮跳过，下轮维护重试
        }
        // - 回收是否生效由 apply 内的 CAS 决定。命令基于陈旧快照时返回
        // stale_recovery；此时不得计入"已回收"（指标会把未生效的回收也报上）。
        bool bRecovered = false;
        try {
            bRecovered = parseJsonStrict(*optPropose, "transition-result").value("ok", false);
        } catch (const std::exception &) {
            bRecovered = false;
        }
        if (!bRecovered) {
            Metrics::instance().increment("sp_conversions_lease_recovery_stale_total");
            continue;
        }
        Metrics::instance().increment("sp_conversions_lease_recovered_total");
        ++nRecovered;
        if (nLimit > 0 && nRecovered >= nLimit) {
            break;
        }
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            bScanDone = true;
        }
    }
    return nRecovered;
}
}  // namespace engine
}  // namespace sp
