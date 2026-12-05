/**
 * @file metastate_snapshot.cpp
 * @brief 元数据状态机的索引重建、快照导出与恢复、巡检报告。
 *
 * 约束：
 *   - 快照格式为 JSON（旧路径）与 format:3 文件（分块传输路径）两种，读端都要能判定。
 *   - 导出按 CF 顺序与键升序迭代；恢复按写入端布局逐段校验，失败即整份拒绝。
 *   - 重建路径只读复制状态，不读时钟；时间戳一律来自记录本身。
 */

#include "engine/metastate.h"
#include "engine/metastate_internal.h"

#include <fcntl.h>
#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "engine/command.h"
#include "engine/keycodec.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {
using namespace metastate_detail;

namespace {
// 派生索引重建的分批上界：与恢复同一口径（条数/字节取先命中者），使重建
// 的常驻内存与前缀规模无关。
constexpr size_t kIndexRebuildBatchOps = 4096;
constexpr uint64_t kIndexRebuildBatchBytes = 8ULL << 20;
}  // namespace

bool MetaState::rebuildIndexesForRestore() {
    if (rebuildIndexes() < 0) {
        logWarn("engine.snapshot_restore_index_rebuild_failed", {{"node_id", m_strNodeId}});
        Metrics::instance().increment("sp_snapshot_index_rebuild_failed_total");
        return false;
    }
    // 恢复成功即换代（§4.1）：本次安装整体替换了索引的权威内容，任何在途的
    // 审计游标都不再代表"已扫过当前状态"，必须废弃重扫；本地游标不是复制完成证据。
    {
        MetastateMutexLock lkGuard(m_upImpl->m_mtx);
        ++m_upImpl->m_u64RestoreEpoch;
    }
    return true;
}

uint64_t MetaState::restoreEpoch() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    return m_upImpl->m_u64RestoreEpoch;
}

bool MetaState::packageIndexComplete() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    return m_upImpl->m_bPkgIndexComplete;
}

bool MetaState::conversionIndexComplete() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    return m_upImpl->m_bConvIndexComplete;
}

int64_t MetaState::rebuildIndexes() {
    // 幂等自愈 / 恢复后确定性重建
    //
    // - 先删两族索引前缀旧键、再按主记录重写（"先删后建"整体覆盖任何分叉）
    // - 键是主记录的纯投影，不使用时间、随机或节点配置，也不推进任何对象可见性。
    // - 分批 WriteBatch（条数与字节双上界）：重建中途崩溃不会留下"半建却已被当成完整"的索引。
    // - 整个过程中完整性保持未知，只有全部批次成功后才发布
    // 因此失败时调用方（安装路径）保持pending/unready，消费者走主记录回退。
    {
        MetastateMutexLock lkGuard(m_upImpl->m_mtx);
        m_upImpl->m_bPkgIndexComplete = false;
        m_upImpl->m_bConvIndexComplete = false;
    }
    // 主记录扫描先完成解码：异常主记录必须报错
    //
    // - 不能静默跳过得出"完整"（静默跳过会把损坏掩盖成"索引里本就没有这个对象"的数据缺失）。
    // - 两个 list 方法各自取锁，且此处不持 MetaState 内部锁，不会与公开方法形成同锁重入。
    std::vector<std::string> vPkgIndexKeys;
    std::vector<std::string> vPackageMetas;
    if (!listPackageMetaOnlyChecked(vPackageMetas)) {
        logError("engine.pkgidx_rebuild_scan_failed", { {"node_id", m_strNodeId} });
        return -1;
    }
    for (const std::string &strJson : vPackageMetas) {
        Json js;
        try {
            js = parseJsonStrict(strJson, "PackageStore");
        } catch (const std::exception &errorParse) {
            logError("engine.pkgidx_rebuild_record_invalid",
                     {{"node_id", m_strNodeId}, {"error", errorParse.what()}});
            return -1;
        }
        const std::string strProjectId = js.value("project_id", "");
        const std::string strPackageId = js.value("package_id", "");
        // - 项目记录（无 package_id）不建索引；空 project 也不建（无归属，列表本就跳过）。
        if (strProjectId.empty() || strPackageId.empty()) {
            continue;
        }
        vPkgIndexKeys.push_back(keyPkgIndex(strProjectId, strPackageId));
    }
    std::vector<std::string> vConvIndexKeys;
    for (const std::string &strJson : listConversions()) {
        Json js;
        try {
            js = parseJsonStrict(strJson, "task");
        } catch (const std::exception &errorParse) {
            logError("engine.convidx_rebuild_record_invalid",
                     {{"node_id", m_strNodeId}, {"error", errorParse.what()}});
            return -1;
        }
        const std::string strProjectId = js.value("project_id", "");
        const std::string strTaskId = js.value("task_id", "");
        if (strProjectId.empty() || strTaskId.empty()) {
            continue;
        }
        vConvIndexKeys.push_back(keyConvIndex(strProjectId, strTaskId));
    }
    std::vector<RawWrite> vBatch;
    uint64_t u64BatchBytes = 0;
    const auto fnFlush = [&]() -> bool {
        if (vBatch.empty()) {
            return true;
        }
        const bool bOk = applyBatch(vBatch);
        vBatch.clear();
        u64BatchBytes = 0;
        return bOk;
    };
    const auto fnAppend = [&](RawWrite write) -> bool {
        u64BatchBytes += write.m_strKey.size() + write.m_strValue.size();
        vBatch.push_back(std::move(write));
        if (vBatch.size() >= kIndexRebuildBatchOps ||
            u64BatchBytes >= kIndexRebuildBatchBytes) {
            return fnFlush();
        }
        return true;
    };
    for (const RawEntry &entry :
         scanGenericWithKeys(kCfMeta, std::string(kPrefixPkgIdx))) {
        if (!fnAppend(rawDelete(kCfMeta, entry.m_strKey))) {
            return -1;
        }
    }
    for (const RawEntry &entry :
         scanGenericWithKeys(kCfMeta, std::string(kPrefixConvIdx))) {
        if (!fnAppend(rawDelete(kCfMeta, entry.m_strKey))) {
            return -1;
        }
    }
    // - 即使没有索引要写，也必须落盘删除批（否则旧的分叉索引不会被清掉）。
    for (const std::string &strKey : vPkgIndexKeys) {
        if (!fnAppend(rawPut(kCfMeta, strKey, std::string()))) {
            return -1;
        }
    }
    for (const std::string &strKey : vConvIndexKeys) {
        if (!fnAppend(rawPut(kCfMeta, strKey, std::string()))) {
            return -1;
        }
    }
    if (!fnFlush()) {
        return -1;
    }
    {
        MetastateMutexLock lkGuard(m_upImpl->m_mtx);
        // - 两族完整性在全部批次落盘后一起发布（同一临界区，读者要么看到旧值要么看到
        // 新值）。单独维护的目的是让"哪一族未证实"可分别观察与回退。
        m_upImpl->m_bPkgIndexComplete = true;
        m_upImpl->m_bConvIndexComplete = true;
    }
    return static_cast<int64_t>(vPkgIndexKeys.size() + vConvIndexKeys.size());
}

uint64_t MetaState::scanEntryCount() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    return m_upImpl->m_u64ScanEntries;
}

void MetaState::resetScanEntryCount() {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_u64ScanEntries = 0;
}

// - 快照

std::string MetaState::snapshotJson() const {
    // - 全量快照：导出各 CF 的全部键值。整个导出过程只持一把统一读锁：
    // 按 CF 分别加锁会在 CF 之间夹入新的 apply，生成跨 CF 不一致的快照
    // （如 meta 已导出、chunks 尚未导出时写入对象，快照里只有对象记录）。
    // RocksDB 迭代器本身按创建时的 SequenceNumber 提供一致读
    //
    // - 锁只负责与恢复/写入的互斥，不负责版本可见性。
    // - 格式 v2：键与值一律 base64。这是必须的：RocksDB 的原始键里含 encodeUint64/encodeUint32
    // 的大端整数（keyPackageVersion、keyAnnotationEpisode、keyAnnotationReview、keyObjectChunk），
    // 数值 ≥128 时出现非 UTF-8 字节。旧实现把原始键直接当 JSON 对象的键，nlohmann
    // 用 error_handler_t::replace 生成 U+FFFD（EF BF BD，3 字节）：
    // 两个键可能替换成同一个键（版本128 与 129 撞键 → 恢复时重复键检查失败 → 节点拒绝启动），
    // 不撞的键被改写成错误的键（版本/episode/块引用静默丢失）。而安装标记里的sha256
    // 是对已损坏的JSON 算的，校验发现不了。
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    Json jsOut = Json::object();
    for (const char *szCf : kVCfNames) {
        Json jsCf = Json::array();
        const auto iterHandle = m_upImpl->m_mapHandles.find(szCf);
        if (iterHandle == m_upImpl->m_mapHandles.end()) {
            continue;
        }
        std::unique_ptr<rocksdb::Iterator> upIter(
            m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), iterHandle->second));
        upIter->SeekToFirst();
        for (; upIter->Valid(); upIter->Next()) {
            // base64（URL 安全变体）保证键值都是合法 ASCII，任意字节都可无损往返。
            jsCf.push_back({{"k", base64UrlEncode(upIter->key().ToStringView())},
                            {"v", base64UrlEncode(upIter->value().ToStringView())}});
        }
        // 迭代器中途 I/O 失败会让导出静默截断
        //
        // - 而安装标记里的 sha256 是对这份截断内容算的；接收端无从发现缺键，装上去就是永久丢数据。
        // - 导出失败必须整份作废：返回空串，调用方（Raft 层）把空快照当"本轮没有可用快照"跳过，
        // 不发布描述符。
        if (!upIter->status().ok()) {
            logWarn("engine.snapshot_export_scan_failed",
                    {{"node_id", m_strNodeId},
                     {"cf", szCf},
                     {"error", upIter->status().ToString()}});
            return std::string();
        }
        jsOut[szCf] = jsCf;
    }
    // - dumpJson 用 error_handler_t::replace，遇到非法 UTF-8 会静默替换；快照是唯一
    // 的恢复依据，绝不能允许任何替换发生。这里改用 strict，编码失败即抛出（导出
    // 失败好过写出一份静默损坏的快照）。
    return canonicalJson({{"commit_index", m_u64CommitIndex},
                          {"term", m_u64Term},
                          {"format", 2},
                          {"data", jsOut}});
}

bool MetaState::restoreSnapshotJson(const std::string &strJson) {
    Json js;
    try {
        js = parseJsonStrict(strJson, "snapshot");
    } catch (const std::exception &) {
        return false;
    }
    if (!js.contains("data") || !js["data"].is_object()) {
        return false;
    }
    // - 格式判定：v2 用 base64 键值数组；无 "format" 字段的是旧格式
    // （键为原始 RocksDB 键，见 snapshotJson 的说明）。
    const uint64_t u64Format = js.value("format", 0ULL);
    if (u64Format != 0 && u64Format != 2) {
        // - 未来版本：本二进制不认识，绝不能按当前规则解释（fail-closed）。
        return false;
    }
    const bool bLegacy = (u64Format == 0);
    // 旧格式快照只有在不含 U+FFFD 时才可恢复：不含说明当时没有发生编码替换
    //
    // - 该快照本身是无损的（绝大多数存量节点属于这种）。
    // - 含 U+FFFD 说明键已被破坏；此时拒绝恢复、拒绝启动，
    // 避免把损坏的键写进状态机（会静默丢数据或因重复键失败）。
    // - 这条修正了"一律拒绝旧格式"的早期方案：那会让所有未受影响的存量节点也无法启动。
    if (bLegacy && strJson.find("\xEF\xBF\xBD") != std::string::npos) {
        logWarn("engine.snapshot_legacy_corrupt",
                {{"detail", "旧格式快照含 U+FFFD（键已被替换破坏），拒绝恢复；"
                            "请用 storage-server inspect-state 检测后再处置"}});
        return false;
    }
    // 落后节点安装快照必须先覆盖"全部"旧状态只写快照中的键会残留已删除的对象、
    // 版本和任务（快照生成后删除的键在快照里本来就不存在）
    //
    // - 因此先收集各 CF 旧键并与快照内容放进同一个 WriteBatch：删旧 + 写新原子提交，
    // 恢复前后都是自洽的完整状态。
    // - §5.6.3：CF 名校验。
    // - 旧 v2 恢复器遇到未知 CF 名会静默 `continue` 跳过
    // 裁决要求只允许明确列出的旧版缺失CF（chunkrefs），其他未知 CF 名必须拒绝，
    // 不可静默跳过（跳过等于把该 CF的内容悄悄丢弃、按当前规则解释未知数据）。
    for (const auto &[strCf, jsCf] : js["data"].items()) {
        (void)jsCf;
        bool bKnown = false;
        for (const char *szKnown : kVCfNames) {
            if (strCf == szKnown) {
                bKnown = true;
                break;
            }
        }
        if (!bKnown) {
            logWarn("engine.snapshot_unknown_cf",
                    {{"node_id", m_strNodeId}, {"cf", strCf}});
            return false;
        }
    }
    // §8：整体恢复从这一刻开始替换状态
    //
    // - 先把两族索引完整性置为未知；不继承恢复前的本地状态，
    // 也不把恢复文件里"碰巧存在"的派生索引当成完整（下面按恢复后的主记录确定性重建）。
    // - 放在全部 fail-closed 校验之后：被拒绝的请求不得扰动完整性。
    {
        MetastateMutexLock lkGuardMark(m_upImpl->m_mtx);
        m_upImpl->m_bPkgIndexComplete = false;
        m_upImpl->m_bConvIndexComplete = false;
    }
    // - unique_lock：恢复主状态期间持内部锁，结束后必须显式释放再重建派生索引
    // （重建会再次取得同一把锁）。
    std::unique_lock<std::mutex> lkGuard(m_upImpl->m_mtx);
    rocksdb::WriteBatch batch;
    // 遍历全部已知 CF（而非只遍历快照里出现的）：旧 v2 快照缺少 chunkrefs 时
    //
    // - 必须清空本地残留索引，绝不能把旧节点残留索引当作快照内容（恢复是快照的纯函数，
    // 绝不合并本地索引）。
    for (const char *szCf : kVCfNames) {
        const std::string strCf = szCf;
        const auto iterHandle = m_upImpl->m_mapHandles.find(strCf);
        if (iterHandle == m_upImpl->m_mapHandles.end()) {
            continue;
        }
        // - 先收集本 CF 全部旧键：迭代器在批量写入前失效前完成枚举。
        // - 逐块代际水位（chunkgen/）随快照复制，恢复必须是快照的纯函数，绝不
        // 合并本地状态：修复启动重放后（§2 的重放起点＝snapshotIndex），
        // (snapshotIndex, commitIndex] 的日志会被确定性重放并重建其间的任意水位，
        // 因此快照里没有的水位本就不该存在。若把本地更大的水位并回来，两个节点
        // 恢复同一份快照后再施加同一条命令会算出不同代际，永久分叉
        // 恢复不确定性。快照自带的 chunkgen/ 键由下方写入循环照常
        // 写入，形状仍是 {"generation":N,"last_index":I}，其 last_index 重放幂等
        // 逻辑不变。
        std::vector<std::string> vOldKeys;
        std::unique_ptr<rocksdb::Iterator> upIter(
            m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), iterHandle->second));
        for (upIter->SeekToFirst(); upIter->Valid(); upIter->Next()) {
            vOldKeys.push_back(upIter->key().ToString());
        }
        // 旧键枚举失败必须整份恢复失败
        //
        // - 漏删的旧键会以"快照里没有的状态"残留（旧对象、旧版本、旧逐块水位）
        // - 恢复就不再是快照的纯函数；同一份快照恢复出的状态取决于本地残留，节点间会永久分叉。
        // - 此刻尚未写任何键（Write 在全部 CF 枚举之后），返回 false 保留旧状态，
        // 由调用方维持pending/unready 并重试。
        if (!upIter->status().ok()) {
            logWarn("engine.snapshot_restore_scan_failed",
                    {{"node_id", m_strNodeId},
                     {"cf", strCf},
                     {"error", upIter->status().ToString()}});
            return false;
        }
        for (const std::string &strKey : vOldKeys) {
            batch.Delete(iterHandle->second, strKey);
        }
        // 快照里没有该 CF：旧 v2 快照缺 chunkrefs 时上面已把本地残留索引全部删除
        //
        // - 即"清空 chunkrefs
        // 并标记索引未就绪"其中的清空一半（未就绪由缺失的功能标记feature/chunkref_index 体现
        // 快照没有它，恢复后 chunkRefIndexReady() 为假）。
        if (!js["data"].contains(strCf)) {
            continue;
        }
        const Json &jsCf = js["data"][strCf];
        if (bLegacy) {
            // - 旧格式：{"<原始键>": "<原始值>"}，直接使用（上面已确认无 U+FFFD）。
            for (const auto &[strKey, jsValue] : jsCf.items()) {
                if (!jsValue.is_string()) {
                    continue;
                }
                batch.Put(iterHandle->second, strKey, jsValue.get<std::string>());
            }
            continue;
        }
        // - v2：`[{"k": "<base64 键>", "v": "<base64 值>"}, ...]`。解码失败即整份
        // 恢复失败（不写任何键）；绝不跳过坏条目继续，那会静默丢数据。
        if (!jsCf.is_array()) {
            return false;
        }
        for (const auto &jsEntry : jsCf) {
            if (!jsEntry.is_object() || !jsEntry.contains("k") || !jsEntry.contains("v")) {
                return false;
            }
            std::string strKey;
            std::string strValue;
            if (!base64UrlDecode(jsEntry["k"].get<std::string>(), strKey) ||
                !base64UrlDecode(jsEntry["v"].get<std::string>(), strValue)) {
                return false;
            }
            batch.Put(iterHandle->second, strKey, strValue);
        }
    }
    rocksdb::WriteOptions options;
    options.sync = true;
    if (!m_upImpl->m_upDb->Write(options, &batch).ok()) {
        return false;
    }
    m_u64CommitIndex = js.value("commit_index", 0ULL);
    m_u64Term = js.value("term", 0ULL);
    // - 恢复是快照的纯函数：水位镜像必须重读，绝不保留本地旧值（旧 v2 快照不含本键时
    // 归 0=未知，对外按基线 cv=1；绝不会把本节点二进制支持版本当成快照已应用版本）。
    loadMaxCommandVersionLocked();
    // 恢复主状态已完成：先释放内部锁再重建派生索引；重建自身要取同一把锁
    //
    // - 持锁调用会自锁死。
    // - 重建失败即整次恢复失败：调用方保持 pending/unready，消费者走主记录回退，
    // 重启重入可再次确定性重建。
    lkGuard.unlock();
    return rebuildIndexesForRestore();
}

// - format:3 文件式快照

namespace {
// 分批恢复的批次边界（按有界 WriteBatch 清空并重建六个 CF）
//
// - 条数与字节同时设界，取先命中者：单批过大→一次压缩/落盘耗时上界失守；批次过小→ 恢复变慢。
// - 8 MiB / 4096 条与同仓其它批量写口径一致。
constexpr uint64_t kRestoreMaxBatchOps = 4096;
constexpr uint64_t kRestoreMaxBatchBytes = 8ULL << 20;

// 刷新一批（达到条数或字节上限时）
//
// - 返回是否成功；失败由调用方终止恢复。
// - pfHook 非空时每成功提交一批以"从 1 起的批次数"调用它；返回 false 表示模拟该批后崩溃
// 恢复立即停止并返回false（分类为"未完成"，不发布边界）。
// - 生产恒为空。
bool flushRestoreBatch(rocksdb::DB *pDb, rocksdb::WriteBatch &batch, uint64_t &u64Ops,
                       uint64_t &u64Bytes, const std::function<bool(uint64_t)> &fnHook,
                       uint64_t &u64BatchNo) {
    if (u64Ops == 0) {
        return true;
    }
    rocksdb::WriteOptions options;
    options.sync = true;  // 已提交状态不得因掉电丢失；安装期间半写由标记保证可重建
    if (!pDb->Write(options, &batch).ok()) {
        return false;
    }
    batch.Clear();
    u64Ops = 0;
    u64Bytes = 0;
    ++u64BatchNo;
    if (fnHook && !fnHook(u64BatchNo)) {
        return false;  // 模拟"该批后崩溃"
    }
    return true;
}
}  // namespace
bool MetaState::exportSnapshotFile(uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                                   SnapshotFileDescriptor *pDesc) {
    const auto session = beginSnapshotExport(u64SnapshotIndex, u64SnapshotTerm);
    if (session == nullptr) {
        return false;
    }
    return finishSnapshotExport(session, pDesc);
}

SnapshotFileRegistry &MetaState::snapshotFileRegistry() {
    return m_upImpl->m_registry;
}

const SnapshotFileRegistry &MetaState::snapshotFileRegistry() const {
    return m_upImpl->m_registry;
}

std::shared_ptr<SnapshotExportHandle> MetaState::beginSnapshotExport(
    uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm) {
    // - 单实例导出门控 + 与恢复/关闭互斥（RocksDB Snapshot 句柄本身不解决
    // 生命周期冲突）。门控由 session 析构释放，任何异常路径也不会漏放。
    {
        std::lock_guard<std::mutex> lkExport(m_upImpl->m_mtxExport);
        if (m_upImpl->m_bExportInFlight || m_upImpl->m_bRestoreInFlight) {
            return nullptr;  // 已有导出/恢复在途：拒绝并发（单实例）
        }
        m_upImpl->m_bExportInFlight = true;
    }
    auto handle = std::make_shared<ExportHandle>();
    ExportHandle *pExport = handle.get();
    pExport->m_pImpl = m_upImpl.get();
    pExport->m_u64SnapshotIndex = u64SnapshotIndex;
    pExport->m_u64SnapshotTerm = u64SnapshotTerm;
    {
        // - 锁内捕获边界与同一个 RocksDB Snapshot：六个 CF 的迭代器都用同一
        // ReadOptions 快照，得到跨 CF 一致的视图。
        MetastateMutexLock lkGuard(m_upImpl->m_mtx);
        if (m_upImpl->m_upDb == nullptr) {
            std::lock_guard<std::mutex> lkExport(m_upImpl->m_mtxExport);
            m_upImpl->m_bExportInFlight = false;
            m_upImpl->m_cvExport.notify_all();
            return nullptr;
        }
        pExport->m_pDb = m_upImpl->m_upDb;
        pExport->m_pSnapshot = pExport->m_pDb->GetSnapshot();
        pExport->m_u64CommitIndex = m_u64CommitIndex;
        pExport->m_u64MetaTerm = m_u64Term;
        pExport->m_u64MaxCommandVersion = m_upImpl->m_u64PersistedCommandVersion;
    }
    return handle;
}

std::string MetaState::finishSnapshotJsonExport(
    const std::shared_ptr<SnapshotExportHandle> &handle) {
    auto *pExport = static_cast<ExportHandle *>(handle.get());
    if (pExport == nullptr || pExport->m_pImpl != m_upImpl.get() ||
        pExport->m_pDb == nullptr || pExport->m_pSnapshot == nullptr) {
        return {};
    }
    rocksdb::ReadOptions options;
    options.snapshot = pExport->m_pSnapshot;
    Json jsOut = Json::object();
    for (const char *szCf : kVCfNames) {
        const auto iterHandle = m_upImpl->m_mapHandles.find(szCf);
        if (iterHandle == m_upImpl->m_mapHandles.end()) {
            continue;
        }
        Json jsCf = Json::array();
        std::unique_ptr<rocksdb::Iterator> upIter(
            pExport->m_pDb->NewIterator(options, iterHandle->second));
        for (upIter->SeekToFirst(); upIter->Valid(); upIter->Next()) {
            jsCf.push_back({{"k", base64UrlEncode(upIter->key().ToStringView())},
                            {"v", base64UrlEncode(upIter->value().ToStringView())}});
        }
        if (!upIter->status().ok()) {
            logWarn("engine.snapshot_export_scan_failed",
                    {{"node_id", m_strNodeId}, {"cf", szCf}, {"phase", "v2_mvcc"},
                     {"error", upIter->status().ToString()}});
            return {};
        }
        jsOut[szCf] = std::move(jsCf);
    }
    return canonicalJson({{"commit_index", pExport->m_u64CommitIndex},
                          {"term", pExport->m_u64MetaTerm}, {"format", 2},
                          {"data", jsOut}});
}

bool MetaState::finishSnapshotExport(const std::shared_ptr<SnapshotExportHandle> &handle,
                                     SnapshotFileDescriptor *pDesc) {
    // 普通路径：命名与描述符语义**逐字节不变**（含不填 commit_index 的既有行为）。
    return finishSnapshotExportImpl(handle, pDesc, /*bActivationScoped=*/false);
}

bool MetaState::finishUniqueActivationSnapshotExportForTest(
    const std::shared_ptr<SnapshotExportHandle> &handle, SnapshotFileDescriptor *pDesc) {
    // 测试 only：独立命名 + 显式 commit_index 的一次性导出；其余算法完全复用。
    return finishSnapshotExportImpl(handle, pDesc, /*bActivationScoped=*/true);
}

bool MetaState::finishSnapshotExportImpl(const std::shared_ptr<SnapshotExportHandle> &handle,
                                         SnapshotFileDescriptor *pDesc, bool bActivationScoped) {
    // - 基类句柄向下转型为具体类型（仅本类内部构造，类型恒正确）。
    auto *pExport = static_cast<ExportHandle *>(handle.get());
    if (pExport == nullptr || pExport->m_pImpl != m_upImpl.get() || pExport->m_pDb == nullptr ||
        pExport->m_pSnapshot == nullptr) {
        return false;
    }
    // ---- 作用域路径的前置条件：全部在任何文件工作之前判定 ----
    //
    // - 必须交出描述符；句柄必须是**本实例**签发、**尚未**释放导出闸门、且本入口只用一次。
    // - 边界必须可证（非零且等于期望边界）：这一步放在写临时文件之前，避免为注定失败的
    //   调用产生任何文件残留。
    // - 普通路径不做这些检查，语义保持原样。
    const std::string strTempSuffix = bActivationScoped ? ".activation-export.sp3.tmp" : ".sp3.tmp";
    if (bActivationScoped) {
        if (pDesc == nullptr) {
            return false;
        }
        if (pExport->m_bGateReleased) {
            return false;  // 已释放闸门的句柄不再可导出
        }
        if (pExport->m_bScopedFinishAttempted) {
            return false;  // 一次性：同一句柄只允许一次作用域导出
        }
        pExport->m_bScopedFinishAttempted = true;
        if (pExport->m_u64CommitIndex == 0 ||
            pExport->m_u64CommitIndex != pExport->m_u64SnapshotIndex) {
            logWarn("engine.snapshot_export_boundary_invalid",
                    {{"node_id", m_strNodeId},
                     {"commit_index", pExport->m_u64CommitIndex},
                     {"boundary", pExport->m_u64SnapshotIndex}});
            return false;
        }
    }
    // 锁外逐记录序列化 + 落盘：不构造整份内存 JSON
    //
    // - 写临时文件 → fsync → 原子改名 → fsync 目录（正文先 durable）
    // 随后由调用方（RaftNode）在同一Raft sync 批次发布描述符。
    // - 提交前崩溃只留可清理的孤儿文件。
    const fs::path pathDir = snapshotDirForRoot(m_config.m_pathRoot);
    // 作用域路径的候选名（在 try 之外声明，供 catch 中的安全交还使用）。
    // 只有确认目标不存在之后才会被赋值。
    std::string strScopedLeasePath;
    try {
        ensureDir(pathDir);
        TempFile tempFile(pathDir, strTempSuffix);
        rocksdb::ReadOptions readOptions;
        readOptions.snapshot = pExport->m_pSnapshot;
        std::shared_ptr<rocksdb::DB> pDb = pExport->m_pDb;

        // - 头部的 record_count 需要先知道总记录数；为不把整份 JSON 放内存，先只读键计数
        // （不复制值），再写头与记录（两次迭代用同一快照，视图一致）。
        uint64_t u64Count = 0;
        for (const char *szCf : kVCfNames) {
            const auto iterHandle = m_upImpl->m_mapHandles.find(szCf);
            if (iterHandle == m_upImpl->m_mapHandles.end()) {
                continue;
            }
            std::unique_ptr<rocksdb::Iterator> upIter(
                pDb->NewIterator(readOptions, iterHandle->second));
            for (upIter->SeekToFirst(); upIter->Valid(); upIter->Next()) {
                ++u64Count;
            }
            if (!upIter->status().ok()) {
                // - 迭代器错误会让计数与随后的写入遍历都"少读"，而 record_count 与
                // total_sha256 仍自洽；接收端无法发现缺键。导出必须显式失败。
                logWarn("engine.snapshot_export_scan_failed",
                        {{"node_id", m_strNodeId}, {"cf", szCf}, {"phase", "v3_count"},
                         {"error", upIter->status().ToString()}});
                return false;
            }
        }
        SnapshotFileHeader header;
        header.m_u64SnapshotIndex = pExport->m_u64SnapshotIndex;
        header.m_u64SnapshotTerm = pExport->m_u64SnapshotTerm;
        header.m_u64CommitIndex = pExport->m_u64CommitIndex;
        header.m_u64MaxCommandVersion = pExport->m_u64MaxCommandVersion;
        header.m_u8CfBitmap = kU8SnapshotKnownCfBitmap;  // 六个 CF 全枚举
        header.m_u64RecordCount = u64Count;

        SnapshotFileWriter writer(tempFile.fd());
        std::string strError;
        if (!writer.writeHeader(header, &strError)) {
            logWarn("engine.snapshot_export_header_failed",
                    {{"node_id", m_strNodeId}, {"error", strError}});
            return false;
        }
        uint64_t u64Records = 0;
        for (const char *szCf : kVCfNames) {
            const auto iterHandle = m_upImpl->m_mapHandles.find(szCf);
            if (iterHandle == m_upImpl->m_mapHandles.end()) {
                continue;
            }
            const uint8_t u8CfId = snapshotCfIdForName(szCf);
            std::unique_ptr<rocksdb::Iterator> upIter(
                pDb->NewIterator(readOptions, iterHandle->second));
            for (upIter->SeekToFirst(); upIter->Valid(); upIter->Next()) {
                const rocksdb::Slice key = upIter->key();
                const rocksdb::Slice value = upIter->value();
                const std::string_view vKey(key.data(), key.size());
                const std::string_view vValue(value.data(), value.size());
                if (!writer.writeRecord(u8CfId, vKey, vValue, &strError)) {
                    logWarn("engine.snapshot_export_record_failed",
                            {{"node_id", m_strNodeId}, {"cf", szCf}, {"error", strError}});
                    return false;
                }
                ++u64Records;
            }
            if (!upIter->status().ok()) {
                // - 与计数遍历同理：写出的记录数可能少于快照里真实存在的键，且
                // record_count / total_sha256 对"已写内容"自洽；这里必须失败。
                logWarn("engine.snapshot_export_scan_failed",
                        {{"node_id", m_strNodeId}, {"cf", szCf}, {"phase", "v3_write"},
                         {"error", upIter->status().ToString()}});
                return false;
            }
        }
        std::string strTotalSha;
        uint64_t u64TotalBytes = 0;
        if (!writer.finish(&strTotalSha, &u64TotalBytes, &strError)) {
            logWarn("engine.snapshot_export_finish_failed",
                    {{"node_id", m_strNodeId}, {"error", strError}});
            return false;
        }
        // 普通路径：命名与既有语义逐字不变。作用域路径：独立前缀 + 独占随机 stem。
        const std::string strStem =
            bActivationScoped
                ? ("activation-export-" + tempFile.path().filename().string())
                : ("snapshot-" + std::to_string(pExport->m_u64SnapshotIndex) + "-" +
                   std::to_string(pExport->m_u64SnapshotTerm) + "-" +
                   strTotalSha.substr(0, 16));
        const std::string strName = strStem + ".sp3";
        const fs::path pathFinal = pathDir / strName;
        if (bActivationScoped) {
            // 存在性检查：POSIX lstat（含符号链接/悬垂链接）；ENOENT 之外任何 errno 都拒绝。
            struct stat resStat {};
            if (::lstat(pathFinal.c_str(), &resStat) == 0) {
                logWarn("engine.snapshot_export_path_exists",
                        {{"node_id", m_strNodeId}, {"path", pathFinal.string()}});
                return false;
            }
            if (errno != ENOENT) {
                const int nErrno = errno;
                logWarn("engine.snapshot_export_path_check_failed",
                        {{"node_id", m_strNodeId}, {"errno", nErrno}});
                return false;
            }
            // 先登记租约再改名：让登记表成为该路径的**唯一**回收权威，
            // 之后任何失败都只经 discardUnprotected 交还，不在本函数里按路径 unlink。
            strScopedLeasePath = pathFinal.string();
            pExport->m_lease = pExport->m_pImpl->m_registry.acquire(strScopedLeasePath);
            if (!pExport->m_lease.valid()) {
                logWarn("engine.snapshot_export_lease_failed",
                        {{"node_id", m_strNodeId}, {"path", strScopedLeasePath}});
                return false;  // 目标尚未创建：无残留可清理
            }
        }
        tempFile.commit(pathFinal);  // fsync + 原子改名 + 目录 fsync
        // §5.2 登记保留引用：文件已 durable
        //
        // - 但描述符尚未发布。
        // - 这段时间文件必须由引用保护；发布前的崩溃/取代路径只能释放自己的引用，
        // 绝不能按路径删除（同名文件可能正被当前描述符或pending 安装使用）。
        if (!bActivationScoped) {
            // 普通路径保持原语义：改名**之后**再登记。
            pExport->m_lease = pExport->m_pImpl->m_registry.acquire(pathFinal.string());
        }
        // 作用域路径的租约已在改名**之前**登记（见上），此处不再重复登记。
        {
            MetastateMutexLock lkGuard(m_upImpl->m_mtx);
            m_upImpl->m_u64LastExportRecords = u64Records;
            m_upImpl->m_u64LastExportBytes = u64TotalBytes;
        }
        if (pDesc != nullptr) {
            pDesc->m_strPath = pathFinal.string();
            pDesc->m_u64Bytes = u64TotalBytes;
            pDesc->m_strSha256 = strTotalSha;
            pDesc->m_u64Index = pExport->m_u64SnapshotIndex;
            pDesc->m_u64Term = pExport->m_u64SnapshotTerm;
            if (bActivationScoped) {
                // 作用域路径额外给出**已发出头部**的同一边界；普通路径保持不填的既有行为。
                // 边界已在发布前校验（非零且等于期望边界），此处只做赋值。
                pDesc->m_u64CommitIndex = pExport->m_u64CommitIndex;
            }
        }
        return true;
    } catch (const std::exception &ex) {
        logWarn("engine.snapshot_export_failed",
                {{"node_id", m_strNodeId}, {"error", ex.what()}});
        if (bActivationScoped) {
            // 作用域路径在异常下也可能已经"改名成功、目录 fsync 失败"或已取得租约：
            // 候选路径只在我们**已确认不存在**之后才登记，因此可以安全交还。
            //
            // - 先释放本函数持有的引用，再交给登记表判定：仍有他人引用/根保护时
            //   `discardUnprotected` 返回 false，绝不误删在途或 current 文件。
            // - `discardUnprotected` 只**登记**待回收（真正的 unlink 由登记表的锁外回收
            //   队列执行），因此本函数不在持锁时删除文件，也不按路径直接 unlink。
            pExport->m_lease = SnapshotFileLease();
            if (!strScopedLeasePath.empty() &&
                !pExport->m_pImpl->m_registry.discardUnprotected(strScopedLeasePath)) {
                // 登记表拒绝（仍有引用/根保护/正在回收）：保守保留文件，不删除。
                logWarn("engine.snapshot_export_orphan_retained",
                        {{"node_id", m_strNodeId}, {"path", strScopedLeasePath}});
            }
        }
        return false;  // TempFile 析构已删除临时文件，不留半份
    }
}

bool MetaState::restoreSnapshotFile(const SnapshotFileDescriptor &desc, uint64_t u64ExpectIndex,
                                    uint64_t u64ExpectTerm) {
    // - 与导出/关闭互斥：等导出结束再恢复（恢复整体替换状态，绝不能与仍在读迭代器的
    // 导出并发）。设置 m_bRestoreInFlight 阻止新的导出进入。
    {
        std::unique_lock<std::mutex> lkExport(m_upImpl->m_mtxExport);
        m_upImpl->m_cvExport.wait(
            lkExport, [this] { return !m_upImpl->m_bExportInFlight; });
        if (m_upImpl->m_bRestoreInFlight) {
            return false;  // 已有恢复在途
        }
        m_upImpl->m_bRestoreInFlight = true;
    }
    struct GateReset {
        MetaState::Impl *m_pImpl;
        ~GateReset() {
            std::lock_guard<std::mutex> lkExport(m_pImpl->m_mtxExport);
            m_pImpl->m_bRestoreInFlight = false;
            m_pImpl->m_cvExport.notify_all();
        }
    } resReset{m_upImpl.get()};

    const int hFd = ::open(desc.m_strPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (hFd < 0) {
        logWarn("engine.snapshot_restore_open_failed",
                {{"node_id", m_strNodeId}, {"path", desc.m_strPath}});
        return false;
    }
    struct FdGuard {
        int m_hFd;
        ~FdGuard() {
            if (m_hFd >= 0) {
                ::close(m_hFd);
            }
        }
    } resFd{hFd};
    struct stat resStat {};
    if (::fstat(hFd, &resStat) != 0 || !S_ISREG(resStat.st_mode)) {
        return false;
    }
    const uint64_t u64FileBytes = static_cast<uint64_t>(resStat.st_size);
    if (u64FileBytes != desc.m_u64Bytes) {
        logWarn("engine.snapshot_restore_size_mismatch",
                {{"node_id", m_strNodeId}, {"expect", desc.m_u64Bytes}, {"actual", u64FileBytes}});
        return false;
    }
    SnapshotFileReader reader(hFd, u64FileBytes);
    SnapshotFileHeader header;
    std::string strError;
    if (!reader.readHeader(&header, &strError)) {
        logWarn("engine.snapshot_restore_header_invalid",
                {{"node_id", m_strNodeId}, {"error", strError}});
        return false;
    }
    // - 头部与安装请求边界必须一致（§5.6.3：边界不一致一律拒绝，不跳过）。
    if ((u64ExpectIndex != 0 && header.m_u64SnapshotIndex != u64ExpectIndex) ||
        header.m_u64SnapshotTerm != u64ExpectTerm) {
        logWarn("engine.snapshot_restore_boundary_mismatch",
                {{"node_id", m_strNodeId},
                 {"header_index", header.m_u64SnapshotIndex},
                 {"header_term", header.m_u64SnapshotTerm}});
        return false;
    }

    // §8：整体恢复从这一刻开始替换状态
    //
    // - 先把两族索引完整性置为未知；不继承恢复前的本地状态，
    // 也不把恢复文件里"碰巧存在"的派生索引当成完整（下面按恢复后的主记录确定性重建）。
    // - 放在全部 fail-closed 校验之后：被拒绝的请求不得扰动完整性。
    {
        MetastateMutexLock lkGuardMark(m_upImpl->m_mtx);
        m_upImpl->m_bPkgIndexComplete = false;
        m_upImpl->m_bConvIndexComplete = false;
    }
    // 恢复全程持 m_mtx 清空并重建期间任何 MetaState 读/写都不得进入（绝不暴露半份 MetaState）
    //
    // - 分批只约束 WriteBatch 大小，不放松互斥。
    // - unique_lock：主状态恢复结束后必须显式释放再重建派生索引（重建会再次取该锁）。
    std::unique_lock<std::mutex> lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr) {
        return false;
    }
    rocksdb::DB *pDb = m_upImpl->m_upDb.get();
    const std::function<bool(uint64_t)> fnBatchHook = m_upImpl->m_fnRestoreBatchHook;
    uint64_t u64BatchNo = 0;

    // - 阶段一：清空全部六个 CF（不合并本地残留；恢复是快照的纯函数）。分批删除，
    // 批与批之间的崩溃由安装标记保证下次从头重建。
    rocksdb::WriteBatch batch;
    uint64_t u64Ops = 0;
    uint64_t u64Bytes = 0;
    for (const char *szCf : kVCfNames) {
        rocksdb::ColumnFamilyHandle *pHandle = handleFor(szCf);
        std::unique_ptr<rocksdb::Iterator> upIter(pDb->NewIterator(rocksdb::ReadOptions(), pHandle));
        for (upIter->SeekToFirst(); upIter->Valid(); upIter->Next()) {
            const rocksdb::Slice key = upIter->key();
            batch.Delete(pHandle, key);
            ++u64Ops;
            u64Bytes += key.size();
            if (u64Ops >= kRestoreMaxBatchOps || u64Bytes >= kRestoreMaxBatchBytes) {
                if (!flushRestoreBatch(pDb, batch, u64Ops, u64Bytes, fnBatchHook, u64BatchNo)) {
                    logWarn("engine.snapshot_restore_clear_failed", {{"node_id", m_strNodeId}});
                    return false;
                }
            }
        }
        // 清空阶段枚举失败 = 有旧键没被删掉
        //
        // - 继续推进会把"快照 + 残留旧键"的混合状态当成恢复完成，恢复就不再是快照的纯函数。
        // - 已提交的清空批次不回滚：安装标记保证调用方保持 pending，重启后从这里从头重建。
        if (!upIter->status().ok()) {
            logWarn("engine.snapshot_restore_scan_failed",
                    {{"node_id", m_strNodeId},
                     {"cf", szCf},
                     {"error", upIter->status().ToString()}});
            return false;
        }
    }
    if (!flushRestoreBatch(pDb, batch, u64Ops, u64Bytes, fnBatchHook, u64BatchNo)) {
        logWarn("engine.snapshot_restore_clear_failed", {{"node_id", m_strNodeId}});
        return false;
    }

    // - 阶段二：按记录流重建六个 CF（有界 WriteBatch）。记录在文件中按 CF ID 单调、
    // 同 CF 键递增排列，reader 已校验；这里只做落盘。空快照（record_count=0）跳过循环。
    if (reader.recordCount() > 0) {
        bool bHasMore = true;
        while (bHasMore) {
            uint8_t u8CfId = 0;
            std::string strKey;
            std::string strValue;
            if (!reader.readRecord(&u8CfId, &strKey, &strValue, &bHasMore, &strError)) {
                logWarn("engine.snapshot_restore_record_invalid",
                        {{"node_id", m_strNodeId}, {"error", strError}});
                return false;
            }
            const char *szCf = snapshotCfNameForId(u8CfId);
            if (szCf == nullptr) {
                logWarn("engine.snapshot_restore_unknown_cf",
                        {{"node_id", m_strNodeId}, {"cf_id", u8CfId}});
                return false;
            }
            rocksdb::ColumnFamilyHandle *pHandle = handleFor(szCf);
            batch.Put(pHandle, strKey, strValue);
            ++u64Ops;
            u64Bytes += strKey.size() + strValue.size();
            if (u64Ops >= kRestoreMaxBatchOps || u64Bytes >= kRestoreMaxBatchBytes) {
                if (!flushRestoreBatch(pDb, batch, u64Ops, u64Bytes, fnBatchHook, u64BatchNo)) {
                    logWarn("engine.snapshot_restore_put_failed", {{"node_id", m_strNodeId}});
                    return false;
                }
            }
        }
    }
    if (!flushRestoreBatch(pDb, batch, u64Ops, u64Bytes, fnBatchHook, u64BatchNo)) {
        logWarn("engine.snapshot_restore_put_failed", {{"node_id", m_strNodeId}});
        return false;
    }

    // - 阶段三：完整校验（末尾内部校验 + total_sha256）。校验失败即拒绝；此时状态已被
    // 清空重建但边界未发布、安装标记仍在，调用方保持 pending，重启后从头重建。
    if (!reader.finishVerify(desc.m_strSha256, &strError)) {
        logWarn("engine.snapshot_restore_verify_failed",
                {{"node_id", m_strNodeId}, {"error", strError}});
        return false;
    }
    // - 校验通过后才发布边界（fail-closed：失败时绝不推进内存边界）。
    m_u64CommitIndex = header.m_u64CommitIndex;
    m_u64Term = header.m_u64SnapshotTerm;
    loadMaxCommandVersionLocked();
    // 主状态已恢复
    //
    // - 释放内部锁后由恢复后的主记录确定性重建全部派生索引（§8）。
    // - 重建失败返回 false：调用方保持安装 pending、不清标记、不进入 ready，消费者走主记录回退
    // 重启重入会再次重建。
    lkGuard.unlock();
    return rebuildIndexesForRestore();
}

uint64_t MetaState::cleanupOrphanSnapshotFiles(const std::string &strKeepPath) {
    std::vector<std::string> vKeep;
    if (!strKeepPath.empty()) {
        vKeep.push_back(strKeepPath);
    }
    return removeUnreferencedSnapshotFiles(snapshotDirForRoot(m_config.m_pathRoot), vKeep);
}

uint64_t MetaState::lastExportRecordCountForTest() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    return m_upImpl->m_u64LastExportRecords;
}

uint64_t MetaState::lastExportBytesForTest() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    return m_upImpl->m_u64LastExportBytes;
}

void MetaState::setRestoreBatchHookForTest(std::function<bool(uint64_t)> fnHook) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_fnRestoreBatchHook = std::move(fnHook);
}

namespace {

// - 键布局审计
// 判定一律走 keycodec::checkKeyLayout 的按偏移解析：变长段按长度前缀声明的字节数
// 读取，随后固定读 be32 / be64，只在协议规定的位置消费分隔符，最后必须恰好到键尾。
// - 禁止 rfind('/') 或把原始键按 '/' 任意切分：合法的大端整数可以含 '/'（0x2F）、0xFF
// 甚至 U+FFFD 原始字节序列（EF BF BD），按字节内容猜形状必然误报，也会让损坏键蒙混过关。
struct KeyFamilyAudit {
    uint64_t m_u64Keys = 0;          // 声明属于该数值键族的键数（含坏键）
    uint64_t m_u64BadKeys = 0;       // 布局不合协议：截断 / 多余后缀 / 坏长度前缀 / 错位分隔符
    uint64_t m_u64BadValues = 0;     // 布局合法但值不是可严格解析的 JSON 记录
    uint64_t m_u64Undecidable = 0;   // 同前缀，但既非数值键族、也非已知记录形状
    uint64_t m_u64Records = 0;       // 同前缀下的普通记录键（不属于数值键族，不计异常）
    uint64_t m_u64SuspectUfffd = 0;  // 键含 U+FFFD 原始字节：可疑信号，不等于数据已丢失
};

// - 值是否是可严格解析的 JSON 记录。布局合法但值不可解析即"损坏值"（与坏键分开报告）。
bool isStrictJsonRecord(std::string_view vValue) {
    try {
        (void)parseJsonStrict(vValue, "inspect_record");
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

std::string hexEncodeBytes(std::string_view vRaw) {
    const char arrHex[] = "0123456789abcdef";
    std::string strOut;
    strOut.reserve(vRaw.size() * 2);
    for (const char chByte : vRaw) {
        const auto byByte = static_cast<unsigned char>(chByte);
        strOut.push_back(arrHex[byByte >> 4U]);
        strOut.push_back(arrHex[byByte & 0x0FU]);
    }
    return strOut;
}

// - 问题键样本：只输出族名、原因与键的十六进制字节，绝不输出业务值或凭据。
// - 数量受限，避免损坏现场把报告放大成无界输出。
void appendInspectSample(Json &jsSamples, bool &bTruncated, const std::string &strFamily,
                         const std::string &strReason, std::string_view vKey) {
    constexpr size_t kMaxSamples = 16;
    if (jsSamples.size() >= kMaxSamples) {
        bTruncated = true;
        return;
    }
    jsSamples.push_back({{"family", strFamily},
                         {"reason", strReason},
                         {"key_hex", hexEncodeBytes(vKey)}});
}

}  // namespace

std::string MetaState::inspectStateReport() const {
    // 只读检测（"检测工具"、按键布局判定）：不写任何键
    //
    // - 供停机后的现场判断与修复后复验使用。
    // - annotation/episode/ 与 annotation/review/ 用真实常量分别扫描计数
    // 旧实现用"anno/"（不匹配任何实际键）且按"后缀可整除 8"猜测，既漏检整族标注键、
    // 又把合法二进制数值误报为损坏。
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    struct FamilySpec {
        KeyLayoutVerdict m_eOk;  // 归本族且布局合法
        KeyLayoutVerdict m_eBad; // 声明归本族但布局不合协议
        const char *m_szName;
        const char *m_szPrefix;
    };
    const FamilySpec vSpecs[] = {
        {KeyLayoutVerdict::kObjectChunkOk, KeyLayoutVerdict::kObjectChunkBad, "object_chunk_ref",
         kPrefixObject},
        {KeyLayoutVerdict::kPackageVersionOk, KeyLayoutVerdict::kPackageVersionBad,
         "package_version", kPrefixPackage},
        {KeyLayoutVerdict::kAnnotationEpisodeOk, KeyLayoutVerdict::kAnnotationEpisodeBad,
         "annotation_episode", kPrefixAnnotationEpisode},
        {KeyLayoutVerdict::kAnnotationReviewOk, KeyLayoutVerdict::kAnnotationReviewBad,
         "annotation_review", kPrefixAnnotationReview},
    };
    KeyFamilyAudit vAudits[sizeof(vSpecs) / sizeof(vSpecs[0])];
    Json jsFamilies = Json::object();
    Json jsSamples = Json::array();
    bool bSamplesTruncated = false;
    uint64_t u64BadKeys = 0;
    uint64_t u64BadValues = 0;
    uint64_t u64Undecidable = 0;
    uint64_t u64Suspect = 0;
    const auto iterHandle = m_upImpl->m_mapHandles.find(kCfMeta);
    // - 扫描失败（迭代器中途 I/O 出错）的族名。命中即"检测未完成"：计数可能偏小，
    // 绝不能输出成 healthy（旧实现不看 status，读失败被当成"没有坏键"）。
    std::vector<std::string> vScanFailedFamilies;
    for (size_t nFamily = 0; nFamily < sizeof(vSpecs) / sizeof(vSpecs[0]); ++nFamily) {
        const FamilySpec &spec = vSpecs[nFamily];
        KeyFamilyAudit &audit = vAudits[nFamily];
        if (iterHandle == m_upImpl->m_mapHandles.end()) {
            // - 元数据 CF 缺失：调用方（只读检测入口）已拒绝这种现场，这里只作防御。
            break;
        }
        std::unique_ptr<rocksdb::Iterator> upIter(
            m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), iterHandle->second));
        for (upIter->Seek(spec.m_szPrefix); upIter->Valid(); upIter->Next()) {
            const rocksdb::Slice sliceKey = upIter->key();
            if (!sliceKey.starts_with(spec.m_szPrefix)) {
                break;
            }
            const std::string strKey = sliceKey.ToString();
            const KeyLayoutVerdict verdict = checkKeyLayout(strKey);
            if (verdict != spec.m_eOk && verdict != spec.m_eBad) {
                if (verdict == KeyLayoutVerdict::kPlainRecord) {
                    ++audit.m_u64Records;
                    continue;
                }
                ++audit.m_u64Undecidable;
                ++u64Undecidable;
                appendInspectSample(jsSamples, bSamplesTruncated, spec.m_szName, "unknown_layout",
                                    strKey);
                continue;
            }
            ++audit.m_u64Keys;
            if (strKey.find("\xEF\xBF\xBD") != std::string::npos) {
                ++audit.m_u64SuspectUfffd;
                ++u64Suspect;
            }
            if (verdict != spec.m_eOk) {
                ++audit.m_u64BadKeys;
                ++u64BadKeys;
                appendInspectSample(jsSamples, bSamplesTruncated, spec.m_szName, "layout", strKey);
                continue;
            }
            if (!isStrictJsonRecord(upIter->value().ToStringView())) {
                ++audit.m_u64BadValues;
                ++u64BadValues;
                // - 只记键与原因，不输出值正文（可能是业务数据/凭据）。
                appendInspectSample(jsSamples, bSamplesTruncated, spec.m_szName, "value_not_json",
                                    strKey);
            }
        }
        // - 本族遍历结束必须复核迭代器状态：中途 I/O 失败会让计数偏小，而"偏小"
        // 会被读成"这些族干净"。记下族名，下面把整体 status 降为 not_completed。
        if (!upIter->status().ok()) {
            vScanFailedFamilies.push_back(spec.m_szName);
        }
    }
    for (size_t nFamily = 0; nFamily < sizeof(vSpecs) / sizeof(vSpecs[0]); ++nFamily) {
        const KeyFamilyAudit &audit = vAudits[nFamily];
        jsFamilies[vSpecs[nFamily].m_szName] = {
            {"keys", audit.m_u64Keys},
            {"bad_keys", audit.m_u64BadKeys},
            // - 兼容字段：旧报告名 bad_suffix，语义即"布局不合法的键"。
            {"bad_suffix", audit.m_u64BadKeys},
            {"bad_values", audit.m_u64BadValues},
            {"undecidable", audit.m_u64Undecidable},
            {"records", audit.m_u64Records},
            {"suspect_ufffd", audit.m_u64SuspectUfffd},
            {"layout", "offset_protocol"},
        };
    }
    // - episode 与 review 的合计（兼容旧字段名）。
    jsFamilies["annotation_episode_or_review"] = {
        {"keys", vAudits[2].m_u64Keys + vAudits[3].m_u64Keys},
        {"bad_keys", vAudits[2].m_u64BadKeys + vAudits[3].m_u64BadKeys},
        {"bad_suffix", vAudits[2].m_u64BadKeys + vAudits[3].m_u64BadKeys},
        {"bad_values", vAudits[2].m_u64BadValues + vAudits[3].m_u64BadValues},
        {"undecidable", vAudits[2].m_u64Undecidable + vAudits[3].m_u64Undecidable},
        {"records", vAudits[2].m_u64Records + vAudits[3].m_u64Records},
        {"suspect_ufffd", vAudits[2].m_u64SuspectUfffd + vAudits[3].m_u64SuspectUfffd},
        {"layout", "offset_protocol"},
    };
    // 项目记录键族（project/<seg>）计数
    //
    // - 以及"仍残留旧键项目记录数"。
    // - 后者是升级检查清单的判据；迁移完成后必须为 0（除非旧二进制又写回了）。
    // - 项目键族本轮不做布局审计，故标 unknown（不能把"没检查"当成"健康"）。
    uint64_t u64ProjectKeys = 0;
    uint64_t u64LegacyProjectRecords = 0;
    if (iterHandle != m_upImpl->m_mapHandles.end()) {
        // - 两个计数各用一条独立迭代器：一条迭代器的 status 无法区分"哪一段读失败"，
        // 分开后失败原因（project / legacy_project）能如实写进报告。
        {
            std::unique_ptr<rocksdb::Iterator> upIter(
                m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), iterHandle->second));
            for (upIter->Seek(kPrefixProject);
                 upIter->Valid() && upIter->key().starts_with(kPrefixProject);
                 upIter->Next()) {
                ++u64ProjectKeys;
            }
            if (!upIter->status().ok()) {
                vScanFailedFamilies.push_back("project");
            }
        }
        {
            std::unique_ptr<rocksdb::Iterator> upIter(
                m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), iterHandle->second));
            for (upIter->Seek(kPrefixPackage);
                 upIter->Valid() && upIter->key().starts_with(kPrefixPackage); upIter->Next()) {
                if (isProjectRecordJson(upIter->value().ToString())) {
                    ++u64LegacyProjectRecords;
                }
            }
            if (!upIter->status().ok()) {
                vScanFailedFamilies.push_back("legacy_project");
            }
        }
    }
    jsFamilies["project"] = {{"keys", u64ProjectKeys},
                             {"bad_keys", 0},
                             {"bad_suffix", 0},
                             {"layout", "unknown"}};
    const bool bHealthy = u64BadKeys == 0 && u64BadValues == 0 && u64Undecidable == 0;
    // - "读不全"压过"坏键"：任一族扫描失败时计数不可信，只能报 not_completed
    // （调用方按"检测未完成"给非零退出码），绝不输出 healthy。
    Json jsOut = {{"status", !vScanFailedFamilies.empty()
                               ? "not_completed"
                               : (bHealthy ? "healthy" : "abnormal")},
                  {"meta_keys", jsFamilies},
                  {"bad_suffix_total", u64BadKeys},
                  {"bad_keys_total", u64BadKeys},
                  {"bad_values_total", u64BadValues},
                  {"undecidable_keys_total", u64Undecidable},
                  {"keys_with_ufffd_total", u64Suspect},
                  {"bad_keys_sample", jsSamples},
                  {"bad_keys_sample_truncated", bSamplesTruncated},
                  {"legacy_project_records", u64LegacyProjectRecords},
                  {"commit_index", m_u64CommitIndex},
                  {"term", m_u64Term}};
    if (!vScanFailedFamilies.empty()) {
        jsOut["scan_failed_families"] = vScanFailedFamilies;
        jsOut["error"] = "键空间扫描未完成（迭代器读取失败），各族计数不完整";
    }
    return canonicalJson(jsOut);
}

}  // namespace engine
}  // namespace sp
