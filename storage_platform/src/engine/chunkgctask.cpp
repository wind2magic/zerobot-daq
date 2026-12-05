/**
 * @file chunkgctask.cpp
 * @brief 分块 GC 任务值与墓碑值的编解码、字段白名单与规范化。
 *
 * 约束：
 *   - 只允许固定字段集（chunk_id / generation / deleted_at_ms / replica_nodes / schema），
 *     出现未知字段即判失败，避免丢弃更新协议写入的语义。
 *   - 副本列表排序去重后落盘；空元素视为集合损坏，整集合作废而不是跳过。
 *   - generation 为 0 的旧墓碑不可解码，留给未迁移告警，不按第 0 代推断可删。
 *   - 解码要求输入与重新编码的字节完全一致，否则返回值 CAS 与摘要会漂移。
 */

#include "engine/chunkgctask.h"

#include <algorithm>
#include <limits>
#include <string>

#include "common/crypto.h"

namespace sp {
namespace engine {

namespace {

// 任务值与墓碑投影共用的字段全集。
//
// - 多出任何一个字段，说明写方与读方对格式的理解已经不一致。
// - "取四字段、丢其余"的比较会清掉未知语义，因此不认识的键直接判失败。
constexpr char kFieldSchema[] = "schema";
constexpr char kFieldChunkId[] = "chunk_id";
constexpr char kFieldGeneration[] = "generation";
constexpr char kFieldReplicaNodes[] = "replica_nodes";
constexpr char kFieldDeletedAtMs[] = "deleted_at_ms";

bool isAllowedField(const std::string &strKey) {
    return strKey == kFieldSchema || strKey == kFieldChunkId ||
           strKey == kFieldGeneration || strKey == kFieldReplicaNodes ||
           strKey == kFieldDeletedAtMs;
}

void setReason(std::string *pstrReason, const std::string &strReason) {
    if (pstrReason != nullptr) {
        *pstrReason = strReason;
    }
}

}  // namespace

bool readChunkGcUint64(const Json &jsObject, const char *szKey, uint64_t &u64Out) {
    if (!jsObject.is_object()) {
        return false;
    }
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_number_integer()) {
        return false;
    }
    if (iterField->is_number_unsigned()) {
        u64Out = iterField->get<uint64_t>();
        return true;
    }
    // - 有符号负值不是合法代际或时刻，按 int64 取出后再判非负。
    const int64_t i64Value = iterField->get<int64_t>();
    if (i64Value < 0) {
        return false;
    }
    u64Out = static_cast<uint64_t>(i64Value);
    return true;
}

bool readChunkGcInt64(const Json &jsObject, const char *szKey, int64_t &i64Out) {
    if (!jsObject.is_object()) {
        return false;
    }
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_number_integer()) {
        return false;
    }
    if (iterField->is_number_unsigned()) {
        const uint64_t u64Value = iterField->get<uint64_t>();
        if (u64Value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return false;
        }
        i64Out = static_cast<int64_t>(u64Value);
        return true;
    }
    i64Out = iterField->get<int64_t>();
    return true;
}

bool normalizeChunkGcReplicaNodes(const std::vector<std::string> &vNodes,
                                  std::vector<std::string> &vOut) {
    vOut.clear();
    for (const std::string &strNode : vNodes) {
        // - 空元素说明副本集合本身已坏，不是少一份副本；不跳过，整集合作废。
        if (strNode.empty()) {
            vOut.clear();
            return false;
        }
        vOut.push_back(strNode);
    }
    std::sort(vOut.begin(), vOut.end());
    vOut.erase(std::unique(vOut.begin(), vOut.end()), vOut.end());
    return true;
}

std::string encodeChunkGcTaskValue(const ChunkGcTask &task) {
    if (!isHexSha256(task.m_strChunkId) || task.m_u64Generation == 0 ||
        task.m_i64DeletedAtMs < 0) {
        return std::string();
    }
    std::vector<std::string> vNodes;
    if (!normalizeChunkGcReplicaNodes(task.m_vReplicaNodes, vNodes) || vNodes.empty()) {
        return std::string();
    }
    const Json jsValue = {{kFieldChunkId, task.m_strChunkId},
                          {kFieldDeletedAtMs, task.m_i64DeletedAtMs},
                          {kFieldGeneration, task.m_u64Generation},
                          {kFieldReplicaNodes, vNodes},
                          {kFieldSchema, kChunkGcTaskSchema}};
    return canonicalJson(jsValue);
}

bool chunkGcTombstoneProjection(const Json &jsTombstone, ChunkGcTask &taskOut,
                                std::string *pstrReason) {
    setReason(pstrReason, std::string());
    if (!jsTombstone.is_object()) {
        setReason(pstrReason, "not_object");
        return false;
    }
    for (auto iterField = jsTombstone.begin(); iterField != jsTombstone.end(); ++iterField) {
        if (!isAllowedField(iterField.key())) {
            // - 未知字段可能由更新版本的协议写入，丢掉等于丢约束。
            setReason(pstrReason, "unknown_field:" + iterField.key());
            return false;
        }
    }
    const std::string strChunkId = jsTombstone.contains(kFieldChunkId) &&
                                           jsTombstone[kFieldChunkId].is_string()
                                       ? jsTombstone[kFieldChunkId].get<std::string>()
                                       : std::string();
    if (!isHexSha256(strChunkId)) {
        setReason(pstrReason, "bad_chunk_id");
        return false;
    }
    uint64_t u64Generation = 0;
    if (!readChunkGcUint64(jsTombstone, kFieldGeneration, u64Generation)) {
        setReason(pstrReason, "bad_generation");
        return false;
    }
    if (u64Generation == 0) {
        // - 旧墓碑（单块删除之前的格式）没有可用代际：留作未迁移告警与审计。
        // - 不能按缺省 0 推断"可删除第 0 代"。
        setReason(pstrReason, "zero_generation");
        return false;
    }
    int64_t i64DeletedAtMs = 0;
    if (!readChunkGcInt64(jsTombstone, kFieldDeletedAtMs, i64DeletedAtMs) ||
        i64DeletedAtMs < 0) {
        setReason(pstrReason, "bad_deleted_at_ms");
        return false;
    }
    const auto iterReplicas = jsTombstone.find(kFieldReplicaNodes);
    if (iterReplicas == jsTombstone.end() || !iterReplicas->is_array()) {
        setReason(pstrReason, "bad_replica_nodes");
        return false;
    }
    std::vector<std::string> vNodes;
    for (const Json &jsNode : *iterReplicas) {
        if (!jsNode.is_string()) {
            setReason(pstrReason, "bad_replica_nodes");
            return false;
        }
        vNodes.push_back(jsNode.get<std::string>());
    }
    std::vector<std::string> vNormalized;
    if (!normalizeChunkGcReplicaNodes(vNodes, vNormalized) || vNormalized.empty()) {
        setReason(pstrReason, "bad_replica_nodes");
        return false;
    }
    if (jsTombstone.contains(kFieldSchema)) {
        uint64_t u64Schema = 0;
        if (!readChunkGcUint64(jsTombstone, kFieldSchema, u64Schema)) {
            setReason(pstrReason, "bad_schema");
            return false;
        }
    }
    ChunkGcTask task;
    task.m_strChunkId = strChunkId;
    task.m_u64Generation = u64Generation;
    task.m_vReplicaNodes = vNormalized;
    task.m_i64DeletedAtMs = i64DeletedAtMs;
    taskOut = task;
    return true;
}

std::string encodeChunkGcTombstoneValue(const ChunkGcTask &task) {
    if (!isHexSha256(task.m_strChunkId) || task.m_u64Generation == 0 ||
        task.m_i64DeletedAtMs < 0) {
        return std::string();
    }
    std::vector<std::string> vNodes;
    if (!normalizeChunkGcReplicaNodes(task.m_vReplicaNodes, vNodes) || vNodes.empty()) {
        return std::string();
    }
    const Json jsValue = {{kFieldChunkId, task.m_strChunkId},
                          {kFieldDeletedAtMs, task.m_i64DeletedAtMs},
                          {kFieldGeneration, task.m_u64Generation},
                          {kFieldReplicaNodes, vNodes}};
    return canonicalJson(jsValue);
}

std::optional<ChunkGcTask> decodeChunkGcTaskValue(std::string_view vValue) {
    Json jsValue;
    try {
        jsValue = parseJsonStrict(vValue, "ChunkGcTask");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    if (!jsValue.is_object() || !jsValue.contains(kFieldSchema)) {
        return std::nullopt;
    }
    uint64_t u64Schema = 0;
    if (!readChunkGcUint64(jsValue, kFieldSchema, u64Schema) ||
        u64Schema != kChunkGcTaskSchema) {
        return std::nullopt;
    }
    ChunkGcTask task;
    if (!chunkGcTombstoneProjection(jsValue, task, nullptr)) {
        return std::nullopt;
    }
    // 任务值只由编码器一处产出，因此输入必须与重新编码的结果逐字节相同。
    //
    // - 副本未排序或有重复、空白不规范时，同一任务会有多种字节形态。
    // - 形态一旦漂移，完整值 CAS 与摘要判定随之失效。
    if (encodeChunkGcTaskValue(task) != vValue) {
        return std::nullopt;
    }
    return task;
}

std::string chunkGcTaskDigest(std::string_view vCanonicalValue) {
    return sha256Hex(vCanonicalValue);
}

}  // namespace engine
}  // namespace sp
