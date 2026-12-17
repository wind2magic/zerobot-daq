/**
 * @file metastate_kv.cpp
 * @brief 元数据状态机的 KV 域：通用扫描、幂等与管理操作记录、功能标记与批量写入。
 *
 * 约束：
 *   - 读不到与不存在必须区分：前者返回错误，不得当成“没有记录”。
 *   - 功能标记键缺失或损坏一律视为未启用，按旧语义处理。
 *   - 扫描有界：分页接口由调用方给出页大小，单次全量扫描只用于小键族。
 *   - 同一把实现锁保护迭代器与计数器，测试用的失败注入也走同一把锁。
 */
#include "engine/metastate.h"
#include "engine/metastate_internal.h"

#include <fcntl.h>
#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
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

// ---- conversion_cancel_resolution 功能标记 ----
namespace {
// 值形如 {"enabled":true}，与索引及 safe_blob_gc 标记同向：键缺失或损坏一律视为未启用。
// 该方向是安全的：读不出来时按旧语义处理，apply 只认命令里的 state，不会把取消裁决当成
// 已生效。启用边界只能由 cv=3 的启用命令在复制日志里建立。
bool decodeConversionCancelResolutionFlag(const std::optional<std::string> &optRaw) {
    if (!optRaw.has_value()) {
        return false;
    }
    try {
        return parseJsonStrict(*optRaw, "conversion_cancel_resolution flag")
            .value("enabled", false);
    } catch (const std::exception &) {
        return false;
    }
}
}  // namespace

bool MetaState::conversionCancelResolutionEnabled() {
    return decodeConversionCancelResolutionFlag(
        readRaw(kCfMeta, keyConversionCancelResolutionFeature()));
}

std::string MetaState::encodeConversionCancelResolutionFlagValue(bool bEnabled) {
    return dumpJson({{"enabled", bEnabled}});
}

bool MetaState::setConversionCancelResolutionFlag(bool bEnabled) {
    return putRaw(kCfMeta, keyConversionCancelResolutionFeature(),
                  encodeConversionCancelResolutionFlagValue(bEnabled));
}

// ---- credential_order_v1 功能标记 ----
bool MetaState::credentialOrderEnabled() {
    // 键缺失或损坏视为未启用，边界之前的日志按旧语义重放。
    // 不缓存：缓存会让启用命令 apply 之后本节点仍按旧语义鉴权的窗口依赖刷新时机。
    const std::optional<std::string> optRaw =
        readRaw(kCfMeta, keyCredentialOrderFeature());
    if (!optRaw.has_value()) {
        return false;
    }
    try {
        return parseJsonStrict(*optRaw, "feature/credential_order_v1").value("enabled", false);
    } catch (const std::exception &) {
        return false;
    }
}

// ---- admin_result_v1 功能标记 ----
// 与其它功能标记同向：键缺失或损坏一律视为未启用。
// 读不出来时按既有行为处理，确定性失败不落盘首个结果，不会把失败首结果已受保证当成已生效。
MetaState::AdminResultFlag MetaState::adminResultFlag() {
    AdminResultFlag flag;
    const auto optRaw = readRaw(kCfMeta, keyAdminResultFeature());
    if (!optRaw.has_value()) {
        return flag;  // 键缺失 = 未启用（旧快照/全新库）
    }
    try {
        const Json jsFlag = parseJsonStrict(*optRaw, "admin_result_v1 flag");
        flag.m_bEnabled = jsFlag.value("enabled", false);
        // 边界时刻只用于诊断与幂等展示，不参与授权与判定。
        // 损坏值统一退化为 0，避免被放大成“极晚边界”之类的假证据。
        flag.m_i64ActivatedAtMs = jsFlag.value("activated_at_ms", int64_t{0});
    } catch (const std::exception &) {
        flag = AdminResultFlag{};
    }
    return flag;
}

bool MetaState::adminResultEnabled() { return adminResultFlag().m_bEnabled; }

std::string MetaState::encodeAdminResultFlagValue(bool bEnabled, int64_t i64ActivatedAtMs) {
    // prior_failures_recorded 恒为 false：边界之前的确定性失败与审计从未落盘，无法补造。
    // 它是激活时留下的历史缺口记录，任何路径都不得改写为 true。
    return dumpJson({{"enabled", bEnabled},
                     {"activated_at_ms", i64ActivatedAtMs},
                     {"prior_failures_recorded", false}});
}

bool MetaState::hasKeyWithPrefix(const std::string &strCf, const std::string &strPrefix) {
    // 点查：一次 Seek 定位到前缀的首个键，比较前缀即可，成本与仓库规模无关。
    // delete_chunks 的 apply 判定因此可以取代全量引用复核。
    bool bOk = true;
    const bool bFound = hasKeyWithPrefixChecked(strCf, strPrefix, &bOk);
    // 不计错误：既有调用点把读不到与不存在同样当作“没有该前缀”。
    // 需要区分二者的调用方（引用判定）必须走 hasKeyWithPrefixChecked，
    // 把读错误当成无引用会删掉活数据。
    return bFound && bOk;
}

bool MetaState::hasKeyWithPrefixChecked(const std::string &strCf, const std::string &strPrefix,
                                        bool *pbOk) {
    if (pbOk != nullptr) {
        *pbOk = true;
    }
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_bFailPrefixChecks) {
        if (pbOk != nullptr) {
            *pbOk = false;  // 测试缝：读不到 ≠ 不存在
        }
        return false;
    }
    if (m_upImpl->m_u64FailPrefixCheckOnCall > 0) {
        if (--m_upImpl->m_u64FailPrefixCheckOnCall == 0) {
            if (pbOk != nullptr) {
                *pbOk = false;  // 测试缝：读不到 ≠ 不存在
            }
            return false;
        }
    }
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), handleFor(strCf)));
    upIter->Seek(strPrefix);
    ++m_upImpl->m_u64ScanEntries;  // 测试缝：定位也计一次
    if (!upIter->status().ok()) {
        if (pbOk != nullptr) {
            *pbOk = false;  // 迭代器出错：读不到 ≠ 不存在
        }
        return false;
    }
    if (!upIter->Valid()) {
        return false;
    }
    return upIter->key().starts_with(strPrefix);
}

void MetaState::resetScanCounter() {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_u64ScanEntries = 0;
}

uint64_t MetaState::scanCounter() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    return m_upImpl->m_u64ScanEntries;
}

void MetaState::failNextBatchForTest() {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_bFailNextBatch = true;
}

void MetaState::failNextCommandVersionWriteForTest() {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_bFailNextCommandVersionWrite = true;
}

uint64_t MetaState::batchWriteCountForTest() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    return m_upImpl->m_u64BatchWrites;
}

void MetaState::failNextScanForTest() {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_bFailNextScan = true;
}

void MetaState::failNextReadForTest(const std::string &strKeyPrefix) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_strFailNextReadPrefix = strKeyPrefix;
}

void MetaState::failPrefixCheckOnCallForTest(uint64_t u64Call) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_u64FailPrefixCheckOnCall = u64Call;
}

void MetaState::setFailPrefixChecksForTest(bool bFail) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_bFailPrefixChecks = bFail;
}

std::optional<std::string> MetaState::getGeneric(const std::string &strCf,
                                                 const std::string &strKey) {
    return readRaw(strCf, strKey);
}

bool MetaState::putGeneric(const std::string &strCf, const std::string &strKey,
                           const std::string &strValue) {
    return putRaw(strCf, strKey, strValue);
}

std::vector<std::string> MetaState::scanGeneric(const std::string &strCf,
                                                const std::string &strPrefix) {
    return scanRaw(strCf, strPrefix);
}

std::vector<MetaState::RawEntry> MetaState::scanGenericWithKeys(const std::string &strCf,
                                                               const std::string &strPrefix) {
    return scanGenericWithKeysFrom(strCf, strPrefix, std::string(), std::numeric_limits<size_t>::max())
        .m_vEntries;
}

bool MetaState::scanGenericWithKeysChecked(const std::string &strCf,
                                           const std::string &strPrefix,
                                           std::vector<RawEntry> &vOut) {
    // 与 scanGenericWithKeys 同一遍历，但把读不到与没有记录分开。
    // 迭代器中途出错时结果不完整，返回 false 并清空 vOut：调用方（Blob 引用判定）不能让部分
    // 结果充当无引用，那会删掉仍被引用的数据。
    vOut.clear();
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_bFailNextScan) {
        m_upImpl->m_bFailNextScan = false;  // 测试缝：只失败一次
        return false;
    }
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), handleFor(strCf)));
    for (upIter->Seek(strPrefix); upIter->Valid(); upIter->Next()) {
        const rocksdb::Slice key = upIter->key();
        if (key.size() < strPrefix.size() ||
            std::memcmp(key.data(), strPrefix.data(), strPrefix.size()) != 0) {
            break;
        }
        ++m_upImpl->m_u64ScanEntries;  // 测试缝：每访问一个键计一次
        vOut.push_back(RawEntry{key.ToString(), upIter->value().ToString()});
    }
    if (!upIter->status().ok()) {
        vOut.clear();
        return false;
    }
    return true;
}

MetaState::ScanPage MetaState::scanGenericWithKeysFrom(const std::string &strCf,
                                                       const std::string &strPrefix,
                                                       const std::string &strAfterKey,
                                                       size_t nMaxEntries) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    ScanPage page;
    if (m_upImpl->m_bFailNextScan) {
        m_upImpl->m_bFailNextScan = false;  // 测试缝：只失败一次
        page.m_bError = true;
        return page;
    }
    if (nMaxEntries == 0) {
        page.m_bTruncated = true;  // 上限为 0：视为立即触顶（调用方通常不这么用）
        return page;
    }
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), handleFor(strCf)));
    // 起始位置：strAfterKey 非空时从其下一个键开始（排他续扫语义）；否则从前缀头。
    std::string strSeek = strPrefix;
    bool bSkipExact = false;
    if (!strAfterKey.empty() &&
        (strAfterKey.size() > strPrefix.size() ||
         strAfterKey.compare(0, strPrefix.size(), strPrefix) == 0)) {
        strSeek = strAfterKey;
        bSkipExact = true;
    }
    for (upIter->Seek(strSeek); upIter->Valid(); upIter->Next()) {
        const rocksdb::Slice key = upIter->key();
        if (key.size() < strPrefix.size() ||
            std::memcmp(key.data(), strPrefix.data(), strPrefix.size()) != 0) {
            break;
        }
        const std::string strKey = key.ToString();
        if (bSkipExact && strKey == strAfterKey) {
            continue;  // 排他：跳过恰好等于游标的键
        }
        if (page.m_vEntries.size() >= nMaxEntries) {
            page.m_bTruncated = true;  // 还有下一条未读：调用方下轮从最后一条续扫
            break;
        }
        ++m_upImpl->m_u64ScanEntries;  // 测试缝
        page.m_vEntries.push_back(RawEntry{strKey, upIter->value().ToString()});
    }
    // 迭代器出错：结果不完整。调用方（保留期回收）据此跳过本轮并计入失败，
    // 绝不当成"没有更多条目"——那会把读取失败报成 0。
    if (!upIter->status().ok()) {
        page.m_bError = true;
    }
    return page;
}

// ---- 单请求一致读句柄（同一 RocksDB Snapshot，不持全局锁） ----

MetaStateReadSnapshot::MetaStateReadSnapshot(
    std::shared_ptr<ReadSnapshotState> upState)
    : m_upState(std::move(upState)) {}

MetaStateReadSnapshot::~MetaStateReadSnapshot() = default;

MetaStateReadSnapshot::MetaStateReadSnapshot(MetaStateReadSnapshot &&) noexcept = default;

MetaStateReadSnapshot &MetaStateReadSnapshot::operator=(
    MetaStateReadSnapshot &&) noexcept = default;

bool MetaStateReadSnapshot::valid() const {
    return m_upState != nullptr && m_upState->m_pImpl != nullptr &&
           m_upState->m_pDb != nullptr && m_upState->m_pSnapshot != nullptr;
}

uint64_t MetaStateReadSnapshot::restoreEpoch() const {
    return m_upState == nullptr ? 0 : m_upState->m_u64RestoreEpoch;
}

uint64_t MetaStateReadSnapshot::commitIndex() const {
    return m_upState == nullptr ? 0 : m_upState->m_u64CommitIndex;
}

uint64_t MetaStateReadSnapshot::term() const {
    return m_upState == nullptr ? 0 : m_upState->m_u64Term;
}

MetaStateReadSnapshot::LookupStatus MetaStateReadSnapshot::get(
    const std::string &strCf, const std::string &strKey, std::string &strValue) const {
    if (!valid()) return LookupStatus::kError;
    const auto iterHandle = m_upState->m_pImpl->m_mapHandles.find(strCf);
    if (iterHandle == m_upState->m_pImpl->m_mapHandles.end() ||
        iterHandle->second == nullptr) {
        return LookupStatus::kError;
    }
    rocksdb::ReadOptions options;
    options.snapshot = m_upState->m_pSnapshot;
    std::string strRead;
    const rocksdb::Status status =
        m_upState->m_pDb->Get(options, iterHandle->second, strKey, &strRead);
    if (status.IsNotFound()) return LookupStatus::kAbsent;
    if (!status.ok()) return LookupStatus::kError;
    strValue = std::move(strRead);
    return LookupStatus::kOk;
}

MetaStateReadSnapshot::Page MetaStateReadSnapshot::scan(
    const std::string &strCf, const std::string &strPrefix,
    const std::string &strAfterKey, std::size_t nMaxEntries) const {
    Page page;
    if (!valid()) return page;
    const auto iterHandle = m_upState->m_pImpl->m_mapHandles.find(strCf);
    if (iterHandle == m_upState->m_pImpl->m_mapHandles.end() ||
        iterHandle->second == nullptr) {
        return page;
    }
    if (nMaxEntries == 0) {
        page.m_bOk = true;
        page.m_bTruncated = true;
        return page;
    }
    rocksdb::ReadOptions options;
    options.snapshot = m_upState->m_pSnapshot;
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upState->m_pDb->NewIterator(options, iterHandle->second));
    std::string strSeek = strPrefix;
    bool bSkipExact = false;
    if (!strAfterKey.empty() &&
        (strAfterKey.size() > strPrefix.size() ||
         strAfterKey.compare(0, strPrefix.size(), strPrefix) == 0)) {
        strSeek = strAfterKey;
        bSkipExact = true;
    }
    for (upIter->Seek(strSeek); upIter->Valid(); upIter->Next()) {
        const rocksdb::Slice key = upIter->key();
        if (key.size() < strPrefix.size() ||
            std::memcmp(key.data(), strPrefix.data(), strPrefix.size()) != 0) {
            break;
        }
        const std::string strKey = key.ToString();
        if (bSkipExact && strKey == strAfterKey) continue;
        if (page.m_vEntries.size() >= nMaxEntries) {
            page.m_bTruncated = true;
            break;
        }
        page.m_vEntries.push_back(
            Entry{strKey, upIter->value().ToString()});
    }
    page.m_bOk = upIter->status().ok();
    if (!page.m_bOk) {
        page.m_vEntries.clear();
    }
    return page;
}

MetaStateReadSnapshot MetaState::beginReadSnapshot() {
    auto upState = std::make_shared<ReadSnapshotState>();
    {
        std::lock_guard<std::mutex> lkRead(m_upImpl->m_mtxRead);
        // 只关闭入口用 m_mtxRead；m_upDb 的发布/清空统一在 m_mtx 下，第二次检查负责
        // 未打开状态，避免在 m_mtxRead 下无锁读 m_upDb。
        if (m_upImpl->m_bClosing) {
            return MetaStateReadSnapshot();
        }
        ++m_upImpl->m_nReadSnapshots;
        // 先绑定 Impl：后续任何异常路径都由 ReadSnapshotState 析构安全减计数。
        upState->m_pImpl = m_upImpl.get();
    }
    {
        // 与 open/close 对 m_upDb / CF 句柄的发布共用 m_mtx；m_mtxRead 已在上面释放，
        // 不存在 m_mtxRead -> m_mtx 的持锁嵌套。
        MetastateMutexLock lkGuard(m_upImpl->m_mtx);
        if (m_upImpl->m_upDb == nullptr) {
            upState.reset();
            return MetaStateReadSnapshot();
        }
        upState->m_pDb = m_upImpl->m_upDb;
        upState->m_pSnapshot = upState->m_pDb->GetSnapshot();
        upState->m_u64RestoreEpoch = m_upImpl->m_u64RestoreEpoch;
        upState->m_u64CommitIndex = m_u64CommitIndex;
        upState->m_u64Term = m_u64Term;
    }
    if (upState->m_pSnapshot == nullptr) {
        upState.reset();
        return MetaStateReadSnapshot();
    }
    return MetaStateReadSnapshot(std::move(upState));
}

MetaState::ScanPage MetaState::scanUploadSessionsFrom(const std::string &strAfterKey,
                                                      size_t nMaxEntries) {
    return scanGenericWithKeysFrom(kCfMeta, "upload-session/", strAfterKey, nMaxEntries);
}

MetaState::ScanPage MetaState::scanConversionRecordsFrom(const std::string &strAfterKey,
                                                         size_t nMaxEntries) {
    return scanGenericWithKeysFrom(kCfMeta, std::string(kPrefixTask) + "conv/",
                                   strAfterKey, nMaxEntries);
}

MetaState::ScanPage MetaState::scanConversionIndexFrom(const std::string &strAfterKey,
                                                       size_t nMaxEntries) {
    return scanGenericWithKeysFrom(kCfMeta, std::string(kPrefixConvIdx),
                                   strAfterKey, nMaxEntries);
}

MetaState::ScanPage MetaState::scanChunkGcPendingFrom(const std::string &strAfterKey,
                                                      size_t nMaxEntries) {
    return scanGenericWithKeysFrom(kCfChunks, kPrefixChunkGcPending,
                                   strAfterKey, nMaxEntries);
}

std::optional<std::string> MetaState::getAdminOpRecord(const std::string &strAdminOpId) {
    if (strAdminOpId.empty()) {
        return std::nullopt;
    }
    return getGeneric(cfMeta(), keyAdminOp(strAdminOpId));
}

std::optional<std::string> MetaState::getAdminAuditRecord(const std::string &strAdminOpId) {
    if (strAdminOpId.empty()) {
        return std::nullopt;
    }
    return getGeneric(cfMeta(), keyAdminAudit(strAdminOpId));
}

MetaState::ScanPage MetaState::scanAdminOpRecordsFrom(const std::string &strAfterKey,
                                                      size_t nMaxEntries) {
    return scanGenericWithKeysFrom(cfMeta(), kPrefixAdminOp, strAfterKey, nMaxEntries);
}

MetaState::ScanPage MetaState::scanAdminAuditRecordsFrom(const std::string &strAfterKey,
                                                         size_t nMaxEntries) {
    return scanGenericWithKeysFrom(cfMeta(), kPrefixAdminAudit, strAfterKey, nMaxEntries);
}

MetaState::RawWrite MetaState::rawPutAdminOp(const std::string &strAdminOpId,
                                             const std::string &strValue) {
    return rawPut(cfMeta(), keyAdminOp(strAdminOpId), strValue);
}

MetaState::RawWrite MetaState::rawDeleteAdminOp(const std::string &strAdminOpId) {
    return rawDelete(cfMeta(), keyAdminOp(strAdminOpId));
}

MetaState::RawWrite MetaState::rawPutAdminAudit(const std::string &strAdminOpId,
                                                const std::string &strValue) {
    return rawPut(cfMeta(), keyAdminAudit(strAdminOpId), strValue);
}

MetaState::RawWrite MetaState::rawDeleteAdminAudit(const std::string &strAdminOpId) {
    return rawDelete(cfMeta(), keyAdminAudit(strAdminOpId));
}

MetaState::RawWrite MetaState::rawPutAdminAuditConflict(const std::string &strAdminOpId,
                                                        const std::string &strFingerprint,
                                                        const std::string &strValue) {
    return rawPut(cfMeta(), keyAdminAuditConflict(strAdminOpId, strFingerprint), strValue);
}

MetaState::RawWrite MetaState::rawPutAdminReclaimSummary(const std::string &strKind,
                                                         uint64_t u64ApplyIndex,
                                                         const std::string &strValue) {
    return rawPut(cfMeta(), keyAdminReclaimSummary(strKind, u64ApplyIndex), strValue);
}

MetaState::BoundedScanResult MetaState::scanPrefixBounded(
    const std::string &strCf, const std::string &strPrefix,
    const std::string &strStartKey, size_t nMaxEntries, uint64_t u64MaxBytes,
    bool bStartKeyExclusive, bool bStrictBytes) {
    // 真分页：一次 Seek 定位后按下标逐条读，同时限定条目数、累计读取字节与迭代器错误。
    // - 默认起点为含端（历史语义）；bStartKeyExclusive 时把 strStartKey 当排他游标。
    // - 审计游标记录的是上一轮停在哪条记录或哪个 owner 偏移，下一轮从此续扫。
    // - 预算判断用 RocksDB Slice 的 key/value 长度，在 ToString() 复制之前完成；严格模式下
    //   首条超预算直接失败，不把超预算记录物化成 string。
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    BoundedScanResult result;
    if (m_upImpl->m_bFailNextScan) {
        m_upImpl->m_bFailNextScan = false;  // 测试缝：只失败一次
        return result;                      // m_bOk=false：读不到 ≠ 没有记录
    }
    if (nMaxEntries == 0 || u64MaxBytes == 0) {
        result.m_bHasMore = true;  // 上限为 0：视为立即触顶（与 scanGenericWithKeysFrom 同向）
        result.m_bOk = true;
        if (bStrictBytes && u64MaxBytes == 0) {
            // 严格模式下任何条目都超预算：空页、不前进，且不能当成 EOF。
            result.m_bHasMore = false;
            result.m_bOk = false;
            result.m_bOversizedFirst = true;
        }
        return result;
    }
    const std::string strSeek = strStartKey.empty() ? strPrefix : strStartKey;
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), handleFor(strCf)));
    for (upIter->Seek(strSeek); upIter->Valid(); upIter->Next()) {
        const rocksdb::Slice key = upIter->key();
        if (key.size() < strPrefix.size() ||
            std::memcmp(key.data(), strPrefix.data(), strPrefix.size()) != 0) {
            break;  // 越过前缀：前缀内已无更多键（非触顶）
        }
        if (bStartKeyExclusive && !strStartKey.empty() &&
            key.compare(rocksdb::Slice(strStartKey)) == 0) {
            continue;  // 排他：跳过恰好等于游标的键
        }
        const rocksdb::Slice value = upIter->value();
        const uint64_t u64EntryBytes =
            static_cast<uint64_t>(key.size()) + static_cast<uint64_t>(value.size());
        if (result.m_vEntries.size() >= nMaxEntries) {
            result.m_bHasMore = true;  // 行数上限先命中：调用方从最后一条之后续扫
            break;
        }
        if (bStrictBytes && u64EntryBytes > u64MaxBytes) {
            if (result.m_vEntries.empty()) {
                // 首条记录本身超预算：空页 + 不前进，调用方必须提高预算或报告超限，
                // 绝不能当成 EOF，也不能接受超预算记录。
                result.m_bHasMore = false;
                result.m_bOk = false;
                result.m_bOversizedFirst = true;
                return result;
            }
            result.m_bHasMore = true;
            break;
        }
        // 默认语义保留"至少接受一条"：否则单条超预算会得到空页 + hasMore，调用方会误读
        // 成前缀已扫尽。严格模式已在上面把首条超预算显式区分为失败。
        if (!result.m_vEntries.empty() &&
            (result.m_u64BytesRead > u64MaxBytes ||
             u64EntryBytes > u64MaxBytes - result.m_u64BytesRead)) {
            result.m_bHasMore = true;
            break;
        }
        ++m_upImpl->m_u64ScanEntries;  // 测试缝：每接受一个键计一次
        result.m_u64BytesRead += u64EntryBytes;
        result.m_vEntries.push_back(RawEntry{key.ToString(), value.ToString()});
    }
    if (!upIter->status().ok()) {
        result.m_vEntries.clear();
        result.m_u64BytesRead = 0;
        result.m_bHasMore = false;
        result.m_bOk = false;  // 结果不完整：调用方不得据此认为"没有更多引用"
        return result;
    }
    result.m_bOk = true;
    return result;
}

bool MetaState::applyBatch(const std::vector<RawWrite> &vWrites) {
    // 同一 RocksDB WriteBatch 原子落盘：批量跨 CF、多键，要么全写要么全不写。
    // 状态机 apply 内多键业务更新（版本+包头、任务+幂等）必须走这里，否则
    // 中途崩溃会留下半更新的分叉状态（P4）。
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_bFailNextBatch) {
        // 测试缝（同批性）：整批拒绝，验证"索引写失败则主记录也不落盘"。
        m_upImpl->m_bFailNextBatch = false;
        return false;
    }
    rocksdb::WriteBatch batch;
    for (const RawWrite &write : vWrites) {
        auto *pHandle = handleFor(write.m_strCf);
        if (write.m_bDelete) {
            batch.Delete(pHandle, write.m_strKey);
        } else {
            batch.Put(pHandle, write.m_strKey, write.m_strValue);
        }
    }
    // 已应用命令版本水位与业务写入同批落盘：本命令 cv 更高时水位键也在同一批内，
    // 崩溃不会留下业务已提交而水位未抬高的窗口。空批次同样插入水位。
    const bool bWatermark = appendCommandVersionWatermarkLocked(batch);
    rocksdb::WriteOptions options;
    options.sync = true;  // 已提交状态不得因掉电丢失（同级要求）
    const rocksdb::Status status = m_upImpl->m_upDb->Write(options, &batch);
    ++m_upImpl->m_u64BatchWrites;
    if (!status.ok()) {
        logWarn("engine.metastate_batch_failed", {{"error", status.ToString()}});
        return false;
    }
    if (bWatermark) {
        commitCommandVersionMirrorLocked();
    }
    return true;
}

// ---- 幂等 ----

bool MetaState::putIdempotency(const std::string &strTenant, const std::string &strKey,
                               int nStatus, const std::string &strResponse) {
    return putRaw(kCfIdempotency, keyIdempotency(strTenant, strKey),
                  dumpJson({{"status", nStatus}, {"response", strResponse}}));
}

std::optional<Json> MetaState::getIdempotencyRecord(const std::string &strTenant,
                                                   const std::string &strKey) {
    const auto optRaw = readRaw(kCfIdempotency, keyIdempotency(strTenant, strKey));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    try {
        return parseJsonStrict(*optRaw, "ResultRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::optional<std::pair<int, std::string>> MetaState::getIdempotency(const std::string &strTenant,
                                                                     const std::string &strKey) {
    const auto optRecord = getIdempotencyRecord(strTenant, strKey);
    if (!optRecord.has_value()) {
        return std::nullopt;
    }
    return std::make_pair(optRecord->value("status", 0), optRecord->value("response", ""));
}

// ---- 数据包 ----

void MetaState::putPackageMeta(const std::string &strPackageId, const std::string &strJson) {
    putRaw(kCfMeta, keyPackageMeta(strPackageId),
           strJson);
}

std::optional<std::string> MetaState::getPackageMeta(const std::string &strPackageId) {
    return readRaw(kCfMeta,
                   keyPackageMeta(strPackageId));
}

std::vector<std::string> MetaState::listPackageMetaOnly() {
    // 键过滤：版本键为 package/<seg(pkg)>/version/<be64>，不含 "/meta" 后缀；
    // 只有包元数据键 package/<seg(pkg)>/meta 会被收入。用带键扫描以便按后缀过滤。
    // 旧 listPackageMeta 把每条版本记录也当成一个包返回，purge 对每个伪包再扫一遍全部版本，
    // 外层复杂度退化到 O(V²)。按 "/meta" 后缀过滤后不再出现该退化。
    std::vector<std::string> vOut;
    for (const RawEntry &entry :
         scanGenericWithKeys(kCfMeta, std::string(kPrefixPackage))) {
        if (entry.m_strKey.size() >= 5 &&
            entry.m_strKey.compare(entry.m_strKey.size() - 5, 5, "/meta") == 0) {
            vOut.push_back(entry.m_strValue);
        }
    }
    return vOut;
}

bool MetaState::listPackageMetaOnlyChecked(std::vector<std::string> &vOut) {
    // 与 listPackageMetaOnly 同一键过滤，但走带错误信号的枚举：只读检测必须能区分
    // "一个包都没有"与"没读到"——后者若当成空集合，报告会输出全零健康。
    std::vector<RawEntry> vEntries;
    if (!scanGenericWithKeysChecked(kCfMeta, std::string(kPrefixPackage), vEntries)) {
        vOut.clear();
        return false;
    }
    vOut.clear();
    for (const RawEntry &entry : vEntries) {
        // 键过滤：版本键是 package/<seg(pkg)>/version/<be64>，不含 "/meta" 后缀；
        // 只有包元数据键 package/<seg(pkg)>/meta 会被收入（见 listPackageMetaOnly）。
        if (entry.m_strKey.size() >= 5 &&
            entry.m_strKey.compare(entry.m_strKey.size() - 5, 5, "/meta") == 0) {
            vOut.push_back(entry.m_strValue);
        }
    }
    return true;
}

// ---- 项目记录（与 package/ 键空间分离） ----

std::optional<std::string> MetaState::getProject(const std::string &strProjectId) {
    return readRaw(kCfMeta, keyProject(strProjectId));
}

std::vector<std::string> MetaState::listProjects() {
    return scanRaw(kCfMeta, std::string(kPrefixProject));
}

bool MetaState::putProject(const std::string &strProjectId, const std::string &strJson) {
    return putRaw(kCfMeta, keyProject(strProjectId), strJson);
}

bool MetaState::isProjectRecordJson(const std::string &strJson) {
    // 项目记录的唯一结构性特征：带 project_name、不带 package_id。包元数据记录
    // （packageToJson）恒带 package_id，版本记录也带 package_id——判定因此不会被
    // 误命中，迁移的幂等性正建立在此（再跑一遍时旧键已不存在）。
    Json js;
    try {
        js = parseJsonStrict(strJson, "project-record");
    } catch (const std::exception &) {
        return false;
    }
    if (!js.is_object() || !js.contains("project_name")) {
        return false;
    }
    return !js.contains("package_id");
}

std::optional<std::string> MetaState::getProjectRecord(const std::string &strProjectId) {
    // 新键优先；过渡期内可能只有旧键（运行中安装旧快照会把项目记录带回
    // package/<id>/meta，而迁移不重跑）。
    if (const auto optNew = getProject(strProjectId); optNew.has_value()) {
        return optNew;
    }
    if (const auto optOld = getPackageMeta(strProjectId); optOld.has_value()) {
        if (isProjectRecordJson(*optOld)) {
            return optOld;
        }
    }
    return std::nullopt;
}

namespace {

// 从 package/<len:id>/meta 键里取回 project_id；形状不符返回空串。
// 只接受恰好以 "/meta" 结尾、前缀段是 encodeSegment 编码的键。
std::string projectIdFromPackageMetaKey(const std::string &strKey) {
    const std::string strPrefix(kPrefixPackage);
    const std::string strSuffix("/meta");
    if (strKey.size() <= strPrefix.size() + strSuffix.size() ||
        strKey.compare(0, strPrefix.size(), strPrefix) != 0 ||
        strKey.compare(strKey.size() - strSuffix.size(), strSuffix.size(), strSuffix) != 0) {
        return std::string();
    }
    const std::string strSeg =
        strKey.substr(strPrefix.size(), strKey.size() - strPrefix.size() - strSuffix.size());
    const size_t nColon = strSeg.find(':');
    if (nColon == std::string::npos) {
        return std::string();
    }
    const std::string strLen = strSeg.substr(0, nColon);
    if (strLen.empty() || strLen.size() > 10 ||
        strLen.find_first_not_of("0123456789") != std::string::npos) {
        return std::string();
    }
    const std::string strId = strSeg.substr(nColon + 1);
    if (strId.size() != static_cast<size_t>(std::stoul(strLen))) {
        return std::string();
    }
    return strId;
}

}  // namespace

MetaState::ProjectMigrationResult MetaState::migrateProjectKeys(bool bDryRun) {
    ProjectMigrationResult result;
    // 扫描与写入都经公开 helper（各自加锁），不嵌套持锁调用 applyBatch。
    // 调用时机（引擎启动恢复之后、对外服务之前，或离线子命令）保证没有并发写入。
    std::vector<RawEntry> vEntries =
        scanGenericWithKeys(kCfMeta, std::string(kPrefixPackage));
    std::vector<RawWrite> vWrites;
    for (const RawEntry &entry : vEntries) {
        if (!isProjectRecordJson(entry.m_strValue)) {
            continue;  // 数据包元数据/版本记录：原键原值不动。
        }
        const std::string strProjectId = projectIdFromPackageMetaKey(entry.m_strKey);
        if (strProjectId.empty()) {
            continue;  // 形状异常的项目记录：不猜键，留给 inspect-state 报出。
        }
        result.m_vProjectIds.push_back(strProjectId);
        if (!bDryRun) {
            vWrites.push_back(rawPut(kCfMeta, keyProject(strProjectId), entry.m_strValue));
            vWrites.push_back(rawDelete(kCfMeta, entry.m_strKey));
        }
    }
    result.m_bOk = true;
    if (bDryRun) {
        return result;  // 只报告、零写入。
    }
    if (!vWrites.empty()) {
        // 全部搬迁放进同一个 WriteBatch：要么全搬完、要么一条不动；崩溃不会留下
        // 半迁移状态（旧键删了、新键没写，或反之）。重入时旧键仍全在，整批重跑。
        result.m_bOk = applyBatch(vWrites);
    }
    result.m_u64Migrated = result.m_bOk ? result.m_vProjectIds.size() : 0;
    return result;
}

bool MetaState::putPackageVersion(const std::string &strPackageId, uint64_t u64Version,
                                  const std::string &strJson) {
    return putRaw(kCfMeta, keyPackageVersion(strPackageId, u64Version), strJson);
}

std::optional<std::string> MetaState::getPackageVersion(const std::string &strPackageId,
                                                        uint64_t u64Version) {
    return readRaw(kCfMeta, keyPackageVersion(strPackageId, u64Version));
}

std::vector<std::string> MetaState::listPackageVersions(const std::string &strPackageId) {
    return scanRaw(kCfMeta, keyPackageVersionPrefix(strPackageId) + "/version/");
}

bool MetaState::listPackageVersionsChecked(const std::string &strPackageId,
                                            std::vector<std::string> &vOut) {
    std::vector<RawEntry> vEntries;
    if (!scanGenericWithKeysChecked(kCfMeta,
                                    keyPackageVersionPrefix(strPackageId) + "/version/",
                                    vEntries)) {
        vOut.clear();
        return false;
    }
    vOut.clear();
    vOut.reserve(vEntries.size());
    for (const RawEntry &entry : vEntries) vOut.push_back(entry.m_strValue);
    return true;
}

// ---- 令牌 ----

bool MetaState::putToken(const std::string &strDigest, const std::string &strJson) {
    return putRaw(kCfMeta, keyToken(strDigest), strJson);
}

std::optional<std::string> MetaState::getToken(const std::string &strDigest) {
    return readRaw(kCfMeta, keyToken(strDigest));
}

std::vector<std::string> MetaState::listTokens() {
    return scanRaw(kCfMeta, std::string(kPrefixToken));
}

// ---- 上传会话 ----

std::string uploadSessionPrefix(const std::string &strProjectId) {
    return std::string("upload-session/") + encodeSegment(strProjectId);
}

std::string MetaState::keyUploadSession(const std::string &strProjectId,
                                        const std::string &strUploadId) {
    return uploadSessionPrefix(strProjectId) + "/" + encodeSegment(strUploadId);
}

bool MetaState::putUploadSession(const std::string &strProjectId,
                                 const std::string &strUploadId, const std::string &strJson) {
    return putRaw(kCfMeta, keyUploadSession(strProjectId, strUploadId), strJson);
}

std::optional<std::string> MetaState::getUploadSession(const std::string &strProjectId,
                                                       const std::string &strUploadId) {
    return readRaw(kCfMeta, keyUploadSession(strProjectId, strUploadId));
}

std::string MetaState::keyBlobOwner(const std::string &strBlobId) {
    return std::string("blob-owner/") + encodeSegment(strBlobId);
}

std::vector<std::string> MetaState::listUploadSessions(const std::string &strProjectId) {
    return scanRaw(kCfMeta, uploadSessionPrefix(strProjectId) + "/");
}

std::vector<std::string> MetaState::listAllUploadSessions() {
    return scanRaw(kCfMeta, "upload-session/");
}

// ---- 转换任务 ----

std::vector<std::string> MetaState::listConversions() {
    return scanRaw(kCfMeta, std::string(kPrefixTask) + "conv/");
}

std::string MetaState::conversionPrefix() {
    return std::string(kPrefixTask) + "conv/";
}

void MetaState::putConversion(const std::string &strTaskId, const std::string &strJson) {
    putRaw(kCfMeta, keyConversion(strTaskId), strJson);
}

std::optional<std::string> MetaState::getConversion(const std::string &strTaskId) {
    return readRaw(kCfMeta, keyConversion(strTaskId));
}

// ---- 二级索引 ----

namespace {

// 从索引键里解出两段（project_id, resource_id）；前缀与形状不符返回 nullopt。
// 键形如 "<prefix><seg(project)>/<seg(resource)>"，两段都要恰好消耗到键尾。
bool decodeIndexKey(const std::string &strKey, const std::string &strPrefix,
                    std::string &strOutProject, std::string &strOutResource) {
    if (strKey.size() <= strPrefix.size() ||
        strKey.compare(0, strPrefix.size(), strPrefix) != 0) {
        return false;
    }
    const std::string strRest = strKey.substr(strPrefix.size());
    const size_t nSlash = strRest.find('/');
    if (nSlash == std::string::npos) {
        return false;
    }
    const auto optProject = decodeSegment(strRest.substr(0, nSlash));
    const auto optResource = decodeSegment(strRest.substr(nSlash + 1));
    if (!optProject.has_value() || !optResource.has_value()) {
        return false;
    }
    strOutProject = *optProject;
    strOutResource = *optResource;
    return true;
}

// 通用索引分页：Seek(prefix + encodeSegment(after)) 排他，读 limit+1 条判 hasMore。
// 返回值已按索引键序（即资源 ID 升序）排列。strPrefix 已是某项目的前缀
// （pkgidx/<seg(project)>/），段尾即以 '/' 收束，故剩余部分恰是一个资源段。
MetaState::IdPage listIndexPage(MetaState &state, const std::string &strCf,
                                const std::string &strPrefix, const std::string &strAfterId,
                                int nLimit) {
    MetaState::IdPage page;
    if (nLimit <= 0) {
        return page;
    }
    // 排他下界：Seek 到 prefix+encodeSegment(after) 恰好命中的键跳过（见 ScanPage 语义）。
    const std::string strAfterKey = strAfterId.empty() ? std::string()
                                                       : strPrefix + encodeSegment(strAfterId);
    const MetaState::ScanPage scan =
        state.scanGenericWithKeysFrom(strCf, strPrefix, strAfterKey,
                                      static_cast<size_t>(nLimit));
    if (scan.m_bError) {
        // 读取失败与"没有记录"必须可区分：已读到的键只是前缀的一段，返回它们会让
        // 客户端把读失败当成"到底了"并永久跳过尾部数据。整体作废、由消费者报错。
        MetaState::IdPage failed;
        failed.m_bError = true;
        return failed;
    }
    for (const MetaState::RawEntry &entry : scan.m_vEntries) {
        if (entry.m_strKey.size() <= strPrefix.size()) {
            continue;  // 形状异常：不猜，跳过
        }
        const auto optResource = decodeSegment(entry.m_strKey.substr(strPrefix.size()));
        if (!optResource.has_value()) {
            continue;  // 形状异常：不猜，跳过
        }
        page.m_vIds.push_back(*optResource);
    }
    page.m_bHasMore = scan.m_bTruncated;
    return page;
}

}  // namespace

MetaState::IdPage MetaState::listPackageIdsByProject(const std::string &strProjectId,
                                                     const std::string &strAfterId, int nLimit) {
    // 读取回退：运行中的 InstallSnapshot 可能把 meta CF 换成无索引的旧快照或部分索引。
    // 索引键是纯附加的，旧快照不带；同项目的新写入也会制造部分索引。
    // 判定分两层：
    // - 完整性未证实（整体恢复进行中或重建失败）：一律走主记录回退。
    // - 完整性已发布但前缀为空而主记录非空（外部删改或旧快照）：视为陈旧走回退。
    // restore 是整体替换，不存在半空索引；否则新节点装旧快照后列表会一律返回空，静默丢数据。
    std::vector<std::string> vFallbackPackageMetas;
    const bool bNeedFallback = !packageIndexComplete() || packageIndexEmpty();
    if (bNeedFallback && !listPackageMetaOnlyChecked(vFallbackPackageMetas)) {
        IdPage page;
        page.m_bError = true;
        return page;
    }
    if (!packageIndexComplete() || (packageIndexEmpty() && !vFallbackPackageMetas.empty())) {
        logWarn("engine.pkgidx_stale", {{"project_id", strProjectId}});
        Metrics::instance().increment("sp_pkgidx_stale_total");
        IdPage page;
        if (nLimit <= 0) {
            return page;
        }
        int nFetched = 0;
        for (const std::string &strJson : vFallbackPackageMetas) {
            Json js;
            try {
                js = parseJsonStrict(strJson, "PackageStore");
            } catch (const std::exception &) {
                continue;  // 形态异常：不猜键
            }
            const std::string strId = js.value("package_id", "");
            if (strId.empty() || js.value("project_id", "") != strProjectId) {
                continue;
            }
            if (!strAfterId.empty() && strId <= strAfterId) {
                continue;  // 排他下界
            }
            if (nFetched >= nLimit) {
                page.m_bHasMore = true;
                break;
            }
            page.m_vIds.push_back(strId);
            ++nFetched;
        }
        return page;
    }
    return listIndexPage(*this, kCfMeta, keyPkgIndexPrefix(strProjectId), strAfterId, nLimit);
}

MetaState::IdPage MetaState::listConversionIdsByProject(const std::string &strProjectId,
                                                        const std::string &strAfterId,
                                                        int nLimit) {
    // 回退同 listPackageIdsByProject：标注任务也写 keyConversion，索引缺失时不能静默丢。
    if (!conversionIndexComplete() || (conversionIndexEmpty() && !listConversions().empty())) {
        logWarn("engine.convidx_stale", {{"project_id", strProjectId}});
        Metrics::instance().increment("sp_convidx_stale_total");
        IdPage page;
        if (nLimit <= 0) {
            return page;
        }
        int nFetched = 0;
        for (const std::string &strJson : listConversions()) {
            Json js;
            try {
                js = parseJsonStrict(strJson, "task");
            } catch (const std::exception &) {
                continue;
            }
            const std::string strId = js.value("task_id", "");
            if (strId.empty() || js.value("project_id", "") != strProjectId) {
                continue;
            }
            if (!strAfterId.empty() && strId <= strAfterId) {
                continue;
            }
            if (nFetched >= nLimit) {
                page.m_bHasMore = true;
                break;
            }
            page.m_vIds.push_back(strId);
            ++nFetched;
        }
        return page;
    }
    return listIndexPage(*this, kCfMeta, keyConvIndexPrefix(strProjectId), strAfterId, nLimit);
}

MetaState::IdPage MetaState::listPackageIndexPageForTest(const std::string &strProjectId,
                                                         const std::string &strAfterId,
                                                         int nLimit) {
    // 测试缝：回退分支会先扫 packageIndexEmpty()/主记录，把"下一次扫描失败"的注入消耗掉，
    // 因此只有直连索引分页才能在用例里稳定复现"索引读失败"。
    return listIndexPage(*this, kCfMeta, keyPkgIndexPrefix(strProjectId), strAfterId, nLimit);
}

std::vector<std::pair<std::string, std::string>> MetaState::listAllConversionIndexEntries() {
    std::vector<std::pair<std::string, std::string>> vOut;
    // 回退：完整性未证实（整体恢复进行中或重建失败）或索引前缀被外部删空时，按主记录枚举。
    // 租约恢复等消费者据此不会因派生索引缺失而漏掉任务。
    if (!conversionIndexComplete() || (conversionIndexEmpty() && !listConversions().empty())) {
        logWarn("engine.convidx_stale_all", {{"node_id", m_strNodeId}});
        Metrics::instance().increment("sp_convidx_stale_total");
        for (const std::string &strJson : listConversions()) {
            Json js;
            try {
                js = parseJsonStrict(strJson, "task");
            } catch (const std::exception &) {
                continue;  // 主记录形态异常：不猜键（重建路径会报错，这里只保证不漏)
            }
            const std::string strProjectId = js.value("project_id", "");
            const std::string strTaskId = js.value("task_id", "");
            if (strProjectId.empty() || strTaskId.empty()) {
                continue;
            }
            vOut.emplace_back(strProjectId, strTaskId);
        }
        return vOut;
    }
    for (const RawEntry &entry :
         scanGenericWithKeys(kCfMeta, std::string(kPrefixConvIdx))) {
        std::string strProject;
        std::string strTask;
        if (!decodeIndexKey(entry.m_strKey, std::string(kPrefixConvIdx), strProject, strTask)) {
            continue;  // 形状异常：跳过（不点查）
        }
        vOut.emplace_back(strProject, strTask);
    }
    return vOut;
}

bool MetaState::packageIndexEmpty() {
    const ScanPage page = scanGenericWithKeysFrom(kCfMeta, std::string(kPrefixPkgIdx),
                                                  std::string(), 1);
    return page.m_vEntries.empty();
}

bool MetaState::conversionIndexEmpty() {
    const ScanPage page = scanGenericWithKeysFrom(kCfMeta, std::string(kPrefixConvIdx),
                                                  std::string(), 1);
    return page.m_vEntries.empty();
}

}  // namespace engine
}  // namespace sp
