/**
 * @file metastate.cpp
 * @brief 元数据状态机核心：打开与关闭、列族与原始读写、对象与块记录、块代际与 GC。
 *
 * 约束：
 *   - 所有写入经 RawWrite 批次提交，同批成功或同批失败。
 *   - 键布局由 keycodec.cpp 定义，本文件不自行拼接键。
 *   - 块记录与反向索引在同一批内更新，避免引用计数与对象记录分叉。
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
#include <mutex>
#include <set>
#include <stdexcept>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/timeutil.h"
#include "engine/command.h"
#include "engine/keycodec.h"
#include "engine/lineage_cv13.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {
using namespace metastate_detail;

MetaState::MetaState(Config pConfig, const std::string &strNodeId)
    : m_upImpl(std::make_unique<Impl>()), m_config(std::move(pConfig)),
      m_strNodeId(strNodeId) {}

MetaState::~MetaState() { close(); }

bool MetaState::opened() const {
    return m_upImpl != nullptr && m_upImpl->m_upDb != nullptr;
}

void MetaState::open() {
    {
        std::lock_guard<std::mutex> lkRead(m_upImpl->m_mtxRead);
        m_upImpl->m_bClosing = false;
    }
    rocksdb::Options options;
    options.create_if_missing = true;
    options.create_missing_column_families = true;
    // 状态机是提交顺序的唯一权威：WAL 保持开启，写入不因进程崩溃丢失。
    options.atomic_flush = true;

    const fs::path pathDb = m_config.m_pathRoot / "meta";
    ensureDir(pathDb);

    std::vector<rocksdb::ColumnFamilyDescriptor> vDescriptors;
    vDescriptors.emplace_back(rocksdb::kDefaultColumnFamilyName, rocksdb::ColumnFamilyOptions());
    for (const char *szName : kVCfNames) {
        vDescriptors.emplace_back(szName, rocksdb::ColumnFamilyOptions());
    }
    std::vector<rocksdb::ColumnFamilyHandle *> vHandles;
    rocksdb::DB *pDb = nullptr;
    const rocksdb::Status statusOpen =
        rocksdb::DB::Open(options, pathDb.string(), vDescriptors, &vHandles, &pDb);
    if (!statusOpen.ok()) {
        throw std::runtime_error("RocksDB 打开失败: " + statusOpen.ToString());
    }
    {
        MetastateMutexLock lkGuard(m_upImpl->m_mtx);
        m_upImpl->m_upDb.reset(pDb);
        for (size_t nIndex = 0; nIndex < vHandles.size(); ++nIndex) {
            m_upImpl->m_mapHandles[vDescriptors[nIndex].name] = vHandles[nIndex];
        }
        // 载入已应用命令版本水位（§5.8.5）：缺键记 0（未知），对外读取按基线 cv=1。
        loadMaxCommandVersionLocked();
    }
    logInfo("engine.metastate_open", {{"node_id", m_strNodeId}, {"path", pathDb.string()}});
}

void MetaState::openReadOnly() {
    {
        std::lock_guard<std::mutex> lkRead(m_upImpl->m_mtxRead);
        m_upImpl->m_bClosing = false;
    }
    // 只读检测：不创建目录/CF、不迁移、不写业务键
    //
    // - 现场不完整（目录不存在、CF 缺失、数据库损坏）一律抛出；检测必须显式报"未完成"，
    // 绝不建库后返回全零健康报告。
    const fs::path pathDb = m_config.m_pathRoot / "meta";
    std::error_code resIsDirEc;
    if (!fs::is_directory(pathDb, resIsDirEc)) {
        throw std::runtime_error("元数据库目录不存在（只读检测不创建）: " + pathDb.string());
    }
    std::vector<std::string> vNames;
    const rocksdb::Status statusList =
        rocksdb::DB::ListColumnFamilies(rocksdb::DBOptions(), pathDb.string(), &vNames);
    if (!statusList.ok()) {
        throw std::runtime_error("元数据库只读枚举 Column Family 失败: " + statusList.ToString());
    }
    // - 元数据 CF 缺失时任何键族计数都无从谈起：按"检测未完成"处理。
    if (std::find(vNames.begin(), vNames.end(), std::string(kCfMeta)) == vNames.end()) {
        throw std::runtime_error("元数据库缺少 meta Column Family");
    }
    rocksdb::Options options;
    options.create_if_missing = false;
    options.create_missing_column_families = false;
    options.atomic_flush = true;
    std::vector<rocksdb::ColumnFamilyDescriptor> vDescriptors;
    for (const std::string &strName : vNames) {
        vDescriptors.emplace_back(strName, rocksdb::ColumnFamilyOptions());
    }
    std::vector<rocksdb::ColumnFamilyHandle *> vHandles;
    rocksdb::DB *pDb = nullptr;
    const rocksdb::Status statusOpen = rocksdb::DB::OpenForReadOnly(
        options, pathDb.string(), vDescriptors, &vHandles, &pDb);
    if (!statusOpen.ok()) {
        throw std::runtime_error("RocksDB 只读打开失败: " + statusOpen.ToString());
    }
    {
        MetastateMutexLock lkGuard(m_upImpl->m_mtx);
        m_upImpl->m_upDb.reset(pDb);
        for (size_t nIndex = 0; nIndex < vHandles.size(); ++nIndex) {
            m_upImpl->m_mapHandles[vDescriptors[nIndex].name] = vHandles[nIndex];
        }
        loadMaxCommandVersionLocked();
    }
    logInfo("engine.metastate_open_readonly",
            {{"node_id", m_strNodeId}, {"path", pathDb.string()}});
}

void MetaState::close() {
    if (m_upImpl == nullptr || m_upImpl->m_upDb == nullptr) {
        return;
    }
    // - 先关闭一致读入口并等待已捕获的快照读结束：读句柄持有 CF 指针，必须等它们
    //   全部析构后才能删除句柄。等待期间条件变量释放 m_mtxRead，不阻塞读句柄析构。
    {
        std::unique_lock<std::mutex> lkRead(m_upImpl->m_mtxRead);
        m_upImpl->m_bClosing = true;
        m_upImpl->m_cvRead.wait(lkRead, [this] {
            return m_upImpl->m_nReadSnapshots == 0;
        });
    }
    // - 与 format:3 导出互斥：导出在锁外持同一 DB 的 shared_ptr 与六个 CF 迭代器，
    // 必须等它结束再析构句柄与 DB，否则会用到悬空迭代器/句柄。
    {
        std::unique_lock<std::mutex> lkExport(m_upImpl->m_mtxExport);
        m_upImpl->m_cvExport.wait(lkExport, [this] { return !m_upImpl->m_bExportInFlight; });
    }
    {
        MetastateMutexLock lkGuard(m_upImpl->m_mtx);
        for (auto &[strName, pHandle] : m_upImpl->m_mapHandles) {
            delete pHandle;
        }
        m_upImpl->m_mapHandles.clear();
        m_upImpl->m_upDb.reset();
    }
}

rocksdb::ColumnFamilyHandle *MetaState::handleFor(const std::string &strCf) {
    const auto iterHandle = m_upImpl->m_mapHandles.find(strCf);
    if (iterHandle == m_upImpl->m_mapHandles.end()) {
        throw std::runtime_error("未知的 Column Family: " + strCf);
    }
    return iterHandle->second;
}

// - 已应用命令版本水位
// 调用方须已持 m_upImpl->m_mtx。当且仅当当前正在施加的命令
// （m_u64PendingCommandVersion）比已持久化水位更高时，把水位键追加进 batch 并返回
// true（不改内存镜像；镜像由调用方在 Write 成功后经 commitCommandVersionMirrorLocked
// 推进，避免落盘失败却记录已抬高的假状态）。这样：
// - 无命令在施加（pending==0，如离线引导/迁移）时绝不凭空制造水位证据
// - 同一条命令重放（水位已等于该 cv）时不重复写，天然幂等
// - 值单调不减（max），且只写"已接受命令的 cv"，apply 不读时钟/配置。
bool MetaState::appendCommandVersionWatermarkLocked(rocksdb::WriteBatch &batch) {
    const uint64_t u64Pending = m_upImpl->m_u64PendingCommandVersion;
    if (u64Pending == 0 || u64Pending <= m_upImpl->m_u64PersistedCommandVersion) {
        return false;
    }
    batch.Put(handleFor(kCfMeta), keyMaxCommandVersion(), encodeMaxCommandVersion(u64Pending));
    return true;
}

// - 调用方须已持锁且已确认写入成功：把内存镜像推进到本命令的 cv。
void MetaState::commitCommandVersionMirrorLocked() {
    if (m_upImpl->m_u64PendingCommandVersion > m_upImpl->m_u64PersistedCommandVersion) {
        m_upImpl->m_u64PersistedCommandVersion = m_upImpl->m_u64PendingCommandVersion;
    }
}

// - 调用方须已持 m_upImpl->m_mtx：从 RocksDB 读水位键刷新内存镜像。缺键/损坏记 0（未知）
// - 对外读取（maxCommandVersion）再按基线 cv=1 处理；绝不把二进制当前支持版本当成
// 已应用版本（§5.8.4 明确）。快照恢复后也必须重读（恢复是快照的纯函数）。
void MetaState::loadMaxCommandVersionLocked() {
    std::string strValue;
    const rocksdb::Status status = m_upImpl->m_upDb->Get(
        rocksdb::ReadOptions(), handleFor(kCfMeta), keyMaxCommandVersion(), &strValue);
    if (status.IsNotFound() || !status.ok()) {
        m_upImpl->m_u64PersistedCommandVersion = 0;
        return;
    }
    m_upImpl->m_u64PersistedCommandVersion = decodeMaxCommandVersion(strValue);
}

void MetaState::beginApplyCommand(uint64_t u64CommandVersion) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    m_upImpl->m_u64PendingCommandVersion = u64CommandVersion;
}

bool MetaState::finalizeApplyCommand(bool bApplied) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    // 只有本节点真正施加（非 storage_failure / 非 apply_halted）才承认水位
    //
    // - 命令自身的业务写路径通常已把水位与业务键同批落盘
    // 此处只为没有任何状态机写的命令（如幂等删除命空、业务条件失败）补一次同批写入。
    // - 已在命令内写过的不会重复写，重放幂等。
    bool bPersisted = true;
    if (bApplied) {
        rocksdb::WriteBatch batch;
        if (appendCommandVersionWatermarkLocked(batch)) {
            rocksdb::WriteOptions options;
            options.sync = true;
            if (m_upImpl->m_bFailNextCommandVersionWrite) {
                // - 测试缝：模拟补写失败，不改镜像、不确认施加（恢复路径的落盘失败分支）。
                m_upImpl->m_bFailNextCommandVersionWrite = false;
                bPersisted = false;
                logWarn("engine.max_command_version_write_failed",
                        {{"node_id", m_strNodeId}, {"injected", true}});
            } else if (m_upImpl->m_upDb->Write(options, &batch).ok()) {
                commitCommandVersionMirrorLocked();
            } else {
                // - 落盘失败：不改镜像（保守：宁可少报已应用版本，也不虚构更高 watermark）。
                // - 调用方据此拒绝确认该日志已施加，避免"恢复已生效但水位未落盘"的窗口。
                bPersisted = false;
                logWarn("engine.max_command_version_write_failed", {{"node_id", m_strNodeId}});
            }
        }
    }
    m_upImpl->m_u64PendingCommandVersion = 0;
    return bPersisted;
}

uint64_t MetaState::maxCommandVersion() const {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    // - 缺键（旧 v2 快照 / 尚未施加任何命令）按基线 cv=1：每个二进制至少支持 cv=1，
    // 这是"未上报按最低处理"的安全下界，也符合 §5.9.2 对旧快照的要求。
    return m_upImpl->m_u64PersistedCommandVersion == 0
               ? cmd::kCommandVersionBaseline
               : m_upImpl->m_u64PersistedCommandVersion;
}

namespace {

// P4 Stage B1.3 单次激活记录的键与上限（测试缝专用，不进入任何运行期路径）。
constexpr char kKeyActivationV1[] = "lineage/activation/v1";
constexpr uint64_t kActivationRecordVersion = 1;
// 记录整体上限：必须能容纳 96 KiB 规范激活载荷（再编码进 `payload` 字段后仍有余量）。
constexpr std::size_t kMaxActivationRecordBytes = 128 * 1024;
// 命令版本水位值上限（与 persistFirstActivationForTest 内的局部 256 一致；供只读读取缝复用）。
constexpr std::size_t kMaxActivationWatermarkBytes = 256;
// 记录与载荷的有界预解析：拒绝 NUL/未配平引号转义/超深容器，避免驱动递归解析。
constexpr int kMaxActivationRecordDepth = 8;

bool isBoundedJsonText(std::string_view vText) {
    if (vText.empty() || vText.find('\0') != std::string_view::npos) {
        return false;
    }
    bool bInString = false;
    bool bEscaped = false;
    int nDepth = 0;
    for (const char ch : vText) {
        if (bInString) {
            if (bEscaped) bEscaped = false;
            else if (ch == '\\') bEscaped = true;
            else if (ch == '"') bInString = false;
            continue;
        }
        if (ch == '"') bInString = true;
        else if (ch == '{' || ch == '[') {
            if (++nDepth > kMaxActivationRecordDepth) return false;
        } else if ((ch == '}' || ch == ']') && nDepth > 0) {
            --nDepth;
        }
    }
    return !bInString && !bEscaped;
}

/** @brief 取对象的原始无符号整数字段；缺失/非无符号/不是整数一律失败。 */
bool readRawUnsigned(const Json &jsObject, const char *szKey, uint64_t *pOut) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || !iterField->is_number_unsigned()) {
        return false;
    }
    *pOut = iterField->get<uint64_t>();
    return true;
}

}  // namespace

MetaState::ActivationFixtureResult MetaState::persistFirstActivationForTest(
    std::string_view vPayload, const RaftLog::HistoricalApplyContext &context) {
    // ---- 1) 纯函数校验：全部在取锁之前完成，失败一律不写盘 ----
    if (vPayload.empty() || context.m_u64EntryIndex == 0 || context.m_u64EntryTerm == 0) {
        return ActivationFixtureResult::kInvalid;  // 物理索引/任期必须来自实际上下文
    }
    const RaftConfState &predecessor = context.m_predecessorConf;
    if (!predecessor.m_bSeeded || predecessor.m_u64ConfIndex != predecessor.m_u64CommittedIndex ||
        predecessor.m_u64ConfIndex >= context.m_u64EntryIndex) {
        return ActivationFixtureResult::kInvalid;  // 上下文必须是已提交且严格早于本条目
    }
    // 角色集合：语义上**与顺序无关**。先做有界预算（合计 ≤512、单个 ID ≤128 字节），
    // 再按"同一多重集合"逐项比较；不计集合去重，重复项自然无法与规范载荷匹配。
    const auto fnRoleSetsUsable = [](const std::vector<std::string> &vVoters,
                                     const std::vector<std::string> &vLearners) {
        if (vVoters.empty() || vVoters.size() > lineage_cv13::kMaxRoleEntries ||
            vLearners.size() > lineage_cv13::kMaxRoleEntries - vVoters.size()) {
            return false;
        }
        for (const std::vector<std::string> *pRoleSet : {&vVoters, &vLearners}) {
            for (const std::string &strId : *pRoleSet) {
                if (strId.empty() || strId.size() > lineage_cv13::kMaxNodeIdBytes) return false;
            }
        }
        return true;
    };
    const auto fnSameRoleSet = [](const std::vector<std::string> &vLeft,
                                  const std::vector<std::string> &vRight) {
        if (vLeft.size() != vRight.size()) return false;
        // 有界向量（≤512）排序副本后逐项比较；不改动调用方顺序。
        std::vector<std::string> vSortedLeft = vLeft;
        std::vector<std::string> vSortedRight = vRight;
        std::sort(vSortedLeft.begin(), vSortedLeft.end());
        std::sort(vSortedRight.begin(), vSortedRight.end());
        return vSortedLeft == vSortedRight;
    };
    if (!fnRoleSetsUsable(predecessor.m_vVoters, predecessor.m_vLearners)) {
        return ActivationFixtureResult::kInvalid;
    }
    // 载荷：Stage A 严格解码（唯一的形状权威），再规范再编码以获得确定性身份。
    const std::optional<lineage_cv13::ActivationPayload> optDecoded =
        lineage_cv13::decodeActivationPayload(vPayload);
    if (!optDecoded.has_value()) {
        return ActivationFixtureResult::kInvalid;
    }
    const std::optional<std::string> optCanonicalPayload =
        lineage_cv13::encodeActivationPayload(*optDecoded);
    if (!optCanonicalPayload.has_value()) {
        return ActivationFixtureResult::kInvalid;
    }
    // 载荷与历史上下文必须逐项一致：conf_index 精确相等，角色集合语义相同（顺序无关）。
    if (optDecoded->m_u64ConfIndex != predecessor.m_u64ConfIndex ||
        !fnSameRoleSet(optDecoded->m_vVoters, predecessor.m_vVoters) ||
        !fnSameRoleSet(optDecoded->m_vLearners, predecessor.m_vLearners)) {
        return ActivationFixtureResult::kInvalid;
    }
    // 记录：只含 version/entry_index/entry_term/payload 四个字段，规范形式作为确定性身份。
    std::string strRecord;
    try {
        strRecord = canonicalJson({{"version", kActivationRecordVersion},
                                   {"entry_index", context.m_u64EntryIndex},
                                   {"entry_term", context.m_u64EntryTerm},
                                   {"payload", parseJsonStrict(*optCanonicalPayload, "payload")}});
    } catch (const std::exception &) {
        return ActivationFixtureResult::kInvalid;
    }
    if (strRecord.size() > kMaxActivationRecordBytes) {
        return ActivationFixtureResult::kInvalid;  // 超限即拒绝，不截断
    }

    // ---- 2) 单把锁内：读成对键 → 判定重放/冲突 → 至多一次同批写入 ----
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_upDb == nullptr) {
        return ActivationFixtureResult::kInvalid;  // 库未打开：不写盘
    }
    // 存在未完成的施加作用域（cv≠0）时不介入：本缝不参与 apply 事务。
    if (m_upImpl->m_u64PendingCommandVersion != 0) {
        return ActivationFixtureResult::kInvalid;
    }
    // 有界 PinnableSlice 读取（8.9 只提供带 CF 的 PinnableSlice 重载）；先判长度再解析。
    rocksdb::PinnableSlice sliceRecord;
    rocksdb::PinnableSlice sliceWatermark;
    bool bHaveRecord = false;
    bool bHaveWatermark = false;
    uint64_t u64StoredWatermark = 0;
    try {
        const rocksdb::Status statusRecord = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), handleFor(kCfMeta), kKeyActivationV1, &sliceRecord);
        if (statusRecord.ok()) {
            bHaveRecord = true;
            if (sliceRecord.size() > kMaxActivationRecordBytes) {
                return ActivationFixtureResult::kInvalid;  // 证明超限：失败关闭
            }
        } else if (!statusRecord.IsNotFound()) {
            return ActivationFixtureResult::kInvalid;  // 读失败：失败关闭，不写盘
        }
        const rocksdb::Status statusWatermark = m_upImpl->m_upDb->Get(
            rocksdb::ReadOptions(), handleFor(kCfMeta), keyMaxCommandVersion(),
            &sliceWatermark);
        if (statusWatermark.ok()) {
            bHaveWatermark = true;
            if (sliceWatermark.size() > kMaxActivationWatermarkBytes) {
                return ActivationFixtureResult::kInvalid;  // 水位值必须很小
            }
            const std::string_view vWatermark(sliceWatermark.data(), sliceWatermark.size());
            if (!isBoundedJsonText(vWatermark)) {
                return ActivationFixtureResult::kInvalid;
            }
            // 严格封闭：只有一个 `max_command_version`，且是无符号整数、≥1。
            const Json jsWatermark = parseJsonStrict(vWatermark, "max_command_version");
            if (!jsWatermark.is_object() || jsWatermark.size() != 1 ||
                !readRawUnsigned(jsWatermark, "max_command_version", &u64StoredWatermark) ||
                u64StoredWatermark == 0) {
                return ActivationFixtureResult::kInvalid;
            }
        } else if (!statusWatermark.IsNotFound()) {
            return ActivationFixtureResult::kInvalid;
        }
    } catch (const std::exception &) {
        return ActivationFixtureResult::kInvalid;
    }
    // 原始逻辑水位（缺键 => 0）必须**始终**与常驻镜像相等，无论键是否存在。
    if (u64StoredWatermark != m_upImpl->m_u64PersistedCommandVersion) {
        return ActivationFixtureResult::kInvalid;
    }
    // 成对状态：有证明 ⇒ 水位精确为 13；无证明 ⇒ 不得为 13（>11 无法用现有契约解释）。
    if (bHaveRecord) {
        if (!bHaveWatermark || u64StoredWatermark != lineage_cv13::kActivationCommandVersion) {
            return ActivationFixtureResult::kInvalid;
        }
    } else if (bHaveWatermark) {
        if (u64StoredWatermark == lineage_cv13::kActivationCommandVersion) {
            return ActivationFixtureResult::kInvalid;  // 水位 13 却无证明：矛盾
        }
        if (u64StoredWatermark > cmd::kLineageCommandVersion) {
            return ActivationFixtureResult::kInvalid;
        }
    }
    // 既有记录：**独立**校验其自身一致性（不要求其 conf 等于本次上下文）。
    if (bHaveRecord) {
        if (!isBoundedJsonText(std::string_view(sliceRecord.data(), sliceRecord.size()))) {
            return ActivationFixtureResult::kInvalid;
        }
        try {
            const Json jsStored =
                parseJsonStrict(std::string_view(sliceRecord.data(), sliceRecord.size()),
                                "activation record");
            // 封闭规范形状：恰好这四个字段。
            if (!jsStored.is_object() || jsStored.size() != 4 ||
                !jsStored.contains("version") || !jsStored.contains("entry_index") ||
                !jsStored.contains("entry_term") || !jsStored.contains("payload")) {
                return ActivationFixtureResult::kInvalid;
            }
            // 写入端只产生规范字节；拒绝外部改写，避免再序列化掩盖嵌套整数的词法差异（如 -0）。
            const std::string_view vStoredRecord(sliceRecord.data(), sliceRecord.size());
            if (canonicalJson(jsStored) != vStoredRecord) {
                return ActivationFixtureResult::kInvalid;
            }
            uint64_t u64Version = 0;
            uint64_t u64StoredIndex = 0;
            uint64_t u64StoredTerm = 0;
            if (!readRawUnsigned(jsStored, "version", &u64Version) ||
                u64Version != kActivationRecordVersion ||
                !readRawUnsigned(jsStored, "entry_index", &u64StoredIndex) ||
                !readRawUnsigned(jsStored, "entry_term", &u64StoredTerm) ||
                u64StoredIndex == 0 || u64StoredTerm == 0) {
                return ActivationFixtureResult::kInvalid;
            }
            const auto iterPayload = jsStored.find("payload");
            if (iterPayload == jsStored.end() || !iterPayload->is_object()) {
                return ActivationFixtureResult::kInvalid;
            }
            const std::string strStoredPayload =
                canonicalJson(*iterPayload);  // 规范形态，用于与本次规范字节逐字比较
            const std::optional<lineage_cv13::ActivationPayload> optStoredPayload =
                lineage_cv13::decodeActivationPayload(strStoredPayload);
            if (!optStoredPayload.has_value() ||
                optStoredPayload->m_u64ConfIndex >= u64StoredIndex) {
                // 记录必须自身自洽：conf_index 严格早于它自己的物理条目。
                // index 0 是被允许的（播种配置可为 0）；这里只做结构/位置约束，不代表任何权限。
                return ActivationFixtureResult::kInvalid;
            }
            // 重放判定：先要求**规范载荷逐字节相同**（含 request_id），再比较位置：
            // 同索引必须同任期；或本次索引更新（stored < incoming）且任期不倒退。
            if (strStoredPayload == *optCanonicalPayload && u64StoredIndex == context.m_u64EntryIndex &&
                u64StoredTerm == context.m_u64EntryTerm) {
                return ActivationFixtureResult::kReplayed;
            }
            if (strStoredPayload == *optCanonicalPayload &&
                context.m_u64EntryIndex > u64StoredIndex &&
                context.m_u64EntryTerm >= u64StoredTerm) {
                return ActivationFixtureResult::kReplayed;
            }
            return ActivationFixtureResult::kConflict;  // 载荷不同、同索引异任期、或位置倒退
        } catch (const std::exception &) {
            return ActivationFixtureResult::kInvalid;
        }
    }
    // ---- 3) 成对写入：同批两键，与 applyBatch 的纪律一致 ----
    if (m_upImpl->m_bFailNextBatch) {
        // 测试缝：整批拒绝，两键都不落盘，内存镜像不推进。
        m_upImpl->m_bFailNextBatch = false;
        return ActivationFixtureResult::kStorageFailure;
    }
    rocksdb::WriteBatch batch;
    batch.Put(handleFor(kCfMeta), kKeyActivationV1, strRecord);
    batch.Put(handleFor(kCfMeta), keyMaxCommandVersion(),
              encodeMaxCommandVersion(lineage_cv13::kActivationCommandVersion));
    rocksdb::WriteOptions options;
    options.sync = true;
    const rocksdb::Status status = m_upImpl->m_upDb->Write(options, &batch);
    ++m_upImpl->m_u64BatchWrites;  // 与 applyBatch 一致：只对真正的 Write 计一次
    if (!status.ok()) {
        logWarn("engine.metastate_activation_fixture_write_failed", {{"error", status.ToString()}});
        return ActivationFixtureResult::kStorageFailure;  // 不改内存镜像
    }
    m_upImpl->m_u64PersistedCommandVersion = lineage_cv13::kActivationCommandVersion;
    return ActivationFixtureResult::kStored;
}

// 只读一次读取成对键的精确字节（同一 m_upImpl->m_mtx 内的两次 point Get）。
//
// - 两键在同一临界区读取：verified 写入方（persistFirstActivationForTest）与恢复路径都在该互斥
//   下成对更新，故成对快照不需要额外的 RocksDB Snapshot。
// - 不走 getGeneric、不读内存水位镜像；大小判定在复制之前；IsNotFound -> kAbsent；其它失败/
//   异常 -> kReadError；超上限 -> kTooLarge（不截断）；存在但空串 -> kPresent 空字节。
// - open/close 不受 m_upImpl->m_mtx 串行化：调用方必须排除并发生命周期操作（本接口不改）。
MetaState::ActivationPairRead MetaState::readActivationPairEvidence() const {
    ActivationPairRead read;
    // 默认两键都是 kReadError（含未打开）：失败关闭。
    if (m_upImpl == nullptr || m_upImpl->m_upDb == nullptr) {
        return read;  // 已 close / 未打开：两键读错误
    }
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    // 读取单个键：把 Get 状态折算为四种状态之一（大小判定在复制之前）。
    // const 方法不能调用非 const 的 handleFor()：直接做 const map 查找（同一次 m_mtx 持有下）。
    const auto iterMetaHandle = m_upImpl->m_mapHandles.find(std::string(kCfMeta));
    if (iterMetaHandle == m_upImpl->m_mapHandles.end() || iterMetaHandle->second == nullptr) {
        return read;  // CF 句柄缺失：保守按可读错误处理（两键仍 kReadError）。
    }
    rocksdb::ColumnFamilyHandle *pMetaHandle = iterMetaHandle->second;
    const auto fnReadKey = [this, pMetaHandle](const char *szKey, std::size_t nMaxBytes,
                                               ActivationRawKey *pOut) {
        pOut->m_eState = ActivationKeyReadState::kReadError;
        pOut->m_strBytes.clear();
        try {
            rocksdb::PinnableSlice sliceValue;
            const rocksdb::Status status = m_upImpl->m_upDb->Get(
                rocksdb::ReadOptions(), pMetaHandle, szKey, &sliceValue);
            if (status.ok()) {
                if (sliceValue.size() > nMaxBytes) {
                    pOut->m_eState = ActivationKeyReadState::kTooLarge;  // 不截断
                    return;
                }
                // 拥有型副本（无悬挂视图）；空值同样保留为 kPresent + 空字节。
                if (sliceValue.size() != 0) {
                    pOut->m_strBytes.assign(sliceValue.data(), sliceValue.size());
                }
                pOut->m_eState = ActivationKeyReadState::kPresent;
                return;
            }
            if (status.IsNotFound()) {
                pOut->m_eState = ActivationKeyReadState::kAbsent;
                return;
            }
            pOut->m_eState = ActivationKeyReadState::kReadError;  // 真实读失败
        } catch (const std::exception &) {
            pOut->m_eState = ActivationKeyReadState::kReadError;  // 异常：失败关闭
            pOut->m_strBytes.clear();
        } catch (...) {
            pOut->m_eState = ActivationKeyReadState::kReadError;
            pOut->m_strBytes.clear();
        }
    };
    fnReadKey(kKeyActivationV1, kMaxActivationRecordBytes, &read.m_proof);
    const std::string strWatermarkKey = keyMaxCommandVersion();
    fnReadKey(strWatermarkKey.c_str(), kMaxActivationWatermarkBytes, &read.m_watermark);
    return read;
}


bool MetaState::putRaw(const std::string &strCf, const std::string &strKey,
                       const std::string &strValue) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    // - 默认 WriteOptions 是 sync=false：已提交的状态机状态必须落盘到稳定介质，
    // 否则进程/机器崩溃会丢已提交变更。与 applyBatch 一致显式 sync。
    rocksdb::WriteOptions options;
    options.sync = true;
    // apply 中的命令写入：把"已应用命令版本水位"与业务键放进同一个 WriteBatch
    //
    // - 避免"业务已落盘、水位未落盘"的窗口（回滚检查会漏判更高 cv）。
    // - 非 apply 路径（离线引导/迁移）pending 为 0，水位不追加，保持单键 Put 原语义不变。
    rocksdb::WriteBatch batch;
    const bool bWatermark = appendCommandVersionWatermarkLocked(batch);
    rocksdb::Status status;
    if (bWatermark) {
        batch.Put(handleFor(strCf), strKey, strValue);
        status = m_upImpl->m_upDb->Write(options, &batch);
    } else {
        status = m_upImpl->m_upDb->Put(options, handleFor(strCf), strKey, strValue);
    }
    if (!status.ok()) {
        // - 状态机写入失败是严重故障：不能静默吞掉（否则以为已应用实际未落盘）。
        logWarn("engine.metastate_put_failed",
                {{"cf", strCf}, {"error", status.ToString()}});
        return false;
    }
    if (bWatermark) {
        commitCommandVersionMirrorLocked();
    }
    return true;
}

bool MetaState::putGenericBatch(
    const std::string &strCf,
    const std::vector<std::pair<std::string, std::string>> &vEntries) {
    if (vEntries.empty()) {
        return true;
    }
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    if (m_upImpl->m_bFailNextBatch) {
        // 测试缝（同 applyBatch）：整批拒绝，不构造/写入底层批，也不推进命令版本水位
        // 或内存镜像。生产不设置该标记。
        m_upImpl->m_bFailNextBatch = false;
        return false;
    }
    rocksdb::WriteOptions options;
    options.sync = true;
    rocksdb::WriteBatch batch;
    const bool bWatermark = appendCommandVersionWatermarkLocked(batch);
    rocksdb::ColumnFamilyHandle *pHandle = handleFor(strCf);
    for (const auto &pairEntry : vEntries) {
        batch.Put(pHandle, pairEntry.first, pairEntry.second);
    }
    const rocksdb::Status status = m_upImpl->m_upDb->Write(options, &batch);
    if (!status.ok()) {
        logWarn("engine.metastate_put_batch_failed",
                {{"cf", strCf}, {"entries", std::to_string(vEntries.size())},
                 {"error", status.ToString()}});
        return false;
    }
    if (bWatermark) {
        commitCommandVersionMirrorLocked();
    }
    return true;
}

bool MetaState::deleteRaw(const std::string &strCf, const std::string &strKey) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    rocksdb::WriteOptions options;
    options.sync = true;
    // - 同 putRaw：apply 中的删除也把命令版本水位与删除放进同一个 WriteBatch（§5.8.5）。
    rocksdb::WriteBatch batch;
    const bool bWatermark = appendCommandVersionWatermarkLocked(batch);
    rocksdb::Status status;
    if (bWatermark) {
        batch.Delete(handleFor(strCf), strKey);
        status = m_upImpl->m_upDb->Write(options, &batch);
    } else {
        status = m_upImpl->m_upDb->Delete(options, handleFor(strCf), strKey);
    }
    if (!status.ok()) {
        logWarn("engine.metastate_delete_failed",
                {{"cf", strCf}, {"error", status.ToString()}});
        return false;
    }
    if (bWatermark) {
        commitCommandVersionMirrorLocked();
    }
    return true;
}

std::optional<std::string> MetaState::readRaw(const std::string &strCf,
                                              const std::string &strKey) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    if (!m_upImpl->m_strFailNextReadPrefix.empty() &&
        strKey.rfind(m_upImpl->m_strFailNextReadPrefix, 0) == 0) {
        m_upImpl->m_strFailNextReadPrefix.clear();
        throw std::runtime_error("RocksDB 读取失败: injected read failure");
    }
    std::string strValue;
    const rocksdb::Status status =
        m_upImpl->m_upDb->Get(rocksdb::ReadOptions(), handleFor(strCf), strKey, &strValue);
    if (status.IsNotFound()) {
        return std::nullopt;
    }
    if (!status.ok()) {
        throw std::runtime_error("RocksDB 读取失败: " + status.ToString());
    }
    return strValue;
}

std::vector<std::string> MetaState::scanRaw(const std::string &strCf,
                                            const std::string &strPrefix) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    std::vector<std::string> vOut;
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), handleFor(strCf)));
    for (upIter->Seek(strPrefix); upIter->Valid(); upIter->Next()) {
        const rocksdb::Slice key = upIter->key();
        if (key.size() < strPrefix.size() ||
            std::memcmp(key.data(), strPrefix.data(), strPrefix.size()) != 0) {
            break;
        }
        ++m_upImpl->m_u64ScanEntries;  // 测试缝：每访问一个键计一次
        vOut.push_back(upIter->value().ToString());
    }
    return vOut;
}

// - 对象

bool MetaState::putObject(const ObjectRecord &record) {
    return putRaw(kCfMeta, keyObject(record.m_strObjectId), encodeObject(record));
}

std::optional<ObjectRecord> MetaState::decodeObjectValue(const std::string &strJson) {
    return decodeObject(strJson);
}

bool MetaState::putObjectWithChunkRefs(const ObjectRecord &record) {
    std::vector<RawWrite> vWrites;
    vWrites.push_back(
        rawPut(kCfMeta, keyObject(record.m_strObjectId), encodeObject(record)));
    // 索引维护由功能标记门控；标记未启用时不写任何索引键（所有版本的 apply 一致）
    //
    // - 键为 chunkref/<seg(chunk)>/o/<seg(object)>/<be32 index>，与对象记录同批。
    // - 写规则由 v1 或 v2 标记启用（chunkRefIndexWriteEnabled）；v2
    // 启用命令即"新派生写规则"的复制边界，此后新增/修改引用必须同批维护索引。
    if (chunkRefIndexWriteEnabled()) {
        for (const ChunkRef &ref : record.m_vChunks) {
            if (ref.m_strChunkId.empty()) {
                continue;
            }
            vWrites.push_back(rawPut(
                kCfChunkRefs,
                engine::keyChunkRefObject(ref.m_strChunkId, record.m_strObjectId, ref.m_u32Index),
                chunkRefObjectValue(record.m_strObjectId, ref.m_u32Index)));
        }
    }
    return applyBatch(vWrites);
}

std::vector<ObjectRecord> MetaState::listObjects() {
    std::vector<ObjectRecord> vOut;
    for (const std::string &strRaw : scanRaw(kCfMeta, std::string(kPrefixObject))) {
        const auto optRecord = decodeObject(strRaw);
        if (optRecord.has_value()) {
            vOut.push_back(*optRecord);
        }
    }
    return vOut;
}

std::vector<std::string> MetaState::listObjectChunkRefs() {
    // 键：object/<len:id>/chunk/<be32 index>（keyObjectChunk）
    //
    // - 对象记录的键是 object/<len:id>（不含 "/chunk/"），ChunkRef 记录的键必含该段，
    // 用键后缀区分（用scanGenericWithKeys 拿键，值即 ChunkRef JSON）。
    std::vector<std::string> vOut;
    for (const RawEntry &entry :
         scanGenericWithKeys(kCfMeta, std::string(kPrefixObject))) {
        if (entry.m_strKey.find("/chunk/") != std::string::npos) {
            vOut.push_back(entry.m_strValue);
        }
    }
    return vOut;
}

std::optional<ObjectRecord> MetaState::getObject(const std::string &strObjectId) {
    const auto optRaw = readRaw(kCfMeta, keyObject(strObjectId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return decodeObject(*optRaw);
}

MetaState::DeleteOutcome MetaState::deleteObjectTombstone(const std::string &strObjectId,
                                                          uint64_t u64CommitIndex) {
    const auto optRecord = getObject(strObjectId);
    if (!optRecord.has_value() || optRecord->m_eState == ObjectState::kDeleted) {
        // - 不存在或已是墓碑：删除的幂等语义要求这算成功。维护任务会在多个节点上重跑、
        // 同一条命令会被重放，把它报成失败会让 apply 异常、lastApplied 永久停住。
        return DeleteOutcome::kAbsentOrDeleted;
    }
    ObjectRecord record = *optRecord;
    // - 删除先写墓碑，再由 GC 回收数据（§1 不变量）。
    record.m_eState = ObjectState::kDeleted;
    record.m_u64CommitIndex = u64CommitIndex;
    if (!putObject(record)) {
        return DeleteOutcome::kStorageFailure;
    }
    return DeleteOutcome::kApplied;
}

MetaState::DeleteOutcome MetaState::deleteObjectRaw(const std::string &strObjectId) {
    if (!getObject(strObjectId).has_value()) {
        // - 记录本就不存在（已被别的节点/上一轮回收）：业务上成功，同 delete_object。
        return DeleteOutcome::kAbsentOrDeleted;
    }
    if (!deleteRaw(kCfMeta, keyObject(strObjectId))) {
        return DeleteOutcome::kStorageFailure;
    }
    return DeleteOutcome::kApplied;
}

// - 块

namespace {
// - 墓碑键：与 keyChunk 同 CF，前缀不同（chunkgc/），避免被 reclaimOrphans 的 chunk/ 扫描命中。
std::string keyChunkGc(const std::string &strChunkId) {
    return std::string(kPrefixChunkGc) + strChunkId;
}
}  // namespace

// 代际水位键（按块）：与块记录同 CF、前缀不同（chunkgen/）；删除块记录不得删它
//
// - 按块而不是全局，是为了重放兼容：升级前写入的日志里，新块声明的代际都是 1，
// 逐块水位让重放得到与旧规则相同的值（同一日志在任何节点/任何时刻都得到同一记录），
// 而全局计数器会让"从快照重放旧日志"的节点与"一直在线"的节点算出不同代际，形成永久分叉。
std::string MetaState::keyChunkGeneration(const std::string &strChunkId) {
    return std::string(kPrefixChunkGen) + strChunkId;
}

bool MetaState::putChunk(const ChunkRecord &record) {
    return putRaw(kCfChunks, keyChunk(record.m_strChunkId), encodeChunk(record));
}

// - 本块"已用过"的代际下界 = max(逐块水位, 现有记录代际, 本块回收墓碑代际)：
// - 逐块水位是主依据
// - 现有记录覆盖"同内容并发/重复上传"（水位可能还没写，记录已在）
// - 墓碑（chunkgc/<id>）是旧目录里唯一残留的"已被回收的那一代"：忽略它，升级后
// 回收再重传会分配到同一代际，而墓碑驱动的副本删除重试正好带着那一代，于是删掉
// 新副本（升级边界，评审复核的探针复现过）。
// - fail-closed：水位存在但解析失败时抛出（不退回后者）。块记录被 GC 删掉、墓碑又被
// 清理之后，水位是"这一代用过"的唯一证据；退回 0 会把下界退化成 0，进而给已用过的代际
// 重新分配，迟到的旧代际副本删除正好按那一代匹配，会删掉新副本。
uint64_t MetaState::chunkGenerationFloor(const std::string &strChunkId) {
    uint64_t u64Floor = 0;
    if (const auto optWatermark = readRaw(kCfChunks, keyChunkGeneration(strChunkId));
        optWatermark.has_value()) {
        try {
            u64Floor = parseJsonStrict(*optWatermark, "ChunkGeneration")
                           .value("generation", uint64_t{0});
        } catch (const std::exception &) {
            // 水位损坏：宁可不分配也不分配更小代际
            //
            // - 抛出让 Raft 层不推进 lastApplied （本条命令不生效、状态机保持不变）
            // - 这是"绝不复用代际"的唯一保守方向。
            // - 本函数只在代际分配/写入的 apply 路径（allocateChunkGenerations、
            // putChunkAllocatingGeneration）被调用，没有只读工具会因此抛异常。
            logError("engine.chunk_generation_watermark_corrupt",
                     {{"node_id", m_strNodeId}, {"chunk_id", strChunkId}});
            throw std::runtime_error("块代际水位损坏");
        }
    }
    if (const auto optExisting = getChunk(strChunkId); optExisting.has_value()) {
        u64Floor = std::max(u64Floor, optExisting->m_u64Generation);
    }
    if (const auto optTombstone = getChunkGc(strChunkId); optTombstone.has_value()) {
        try {
            u64Floor = std::max(
                u64Floor,
                parseJsonStrict(*optTombstone, "ChunkGc").value("generation", uint64_t{0}));
        } catch (const std::exception &) {
            // - 墓碑损坏：保守跳过（不据此抬高下界，但分配仍严格大于其余下界）。
        }
    }
    return u64Floor;
}

// - 逐块水位完整读取：不仅取"已用过的最大代际"，还取"最后写入它的 Raft 索引"
// 与"已被实际回收过的最大代际"（max_gc，§5.7）。
// - last_index 用于重放幂等：同一条日志在 lastApplied 未持久化时会被重放，若水位记录的
// last_index 正是当前索引，说明这条已经分配过，必须返回存量值而非再 +1。
// - max_gc 只在删除真正发生时于 delete_chunk/delete_chunks 的 apply 内推进，是预约作废判据
// （reservation <= max_gc）的唯一依据。
// - 值编码 {"generation": N, "last_index": I, "max_gc": G}；last_index/max_gc 缺失
// （旧二进制产物）按 0=未知，于是旧水位不会误判为"当前索引"（索引从 1 起，0 永不等于
// 任何真实索引），也不会把任何预约误判为"已被回收"（0 永不误拒）。
std::optional<MetaState::ChunkGenerationWatermark> MetaState::chunkGenerationWatermark(
    const std::string &strChunkId) {
    const auto optRaw = readRaw(kCfChunks, keyChunkGeneration(strChunkId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "ChunkGeneration");
        ChunkGenerationWatermark watermark;
        watermark.m_u64Generation = js.value("generation", uint64_t{0});
        watermark.m_u64LastIndex = js.value("last_index", uint64_t{0});
        watermark.m_u64MaxGc = js.value("max_gc", uint64_t{0});
        return watermark;
    } catch (const std::exception &) {
        // 损坏：本函数按 optional 契约返回 nullopt
        //
        // - 调用方当作"该块没有可用水位"。
        // - 与 chunkGenerationFloor的 fail-closed 抛出不同：那里是分配决策，
        // 损坏时算出的更小代际会复用已用代际；这里是查询，各调用点自行决定保守方向。
        // - 损坏的水位最终需要人工处置（inspect-state的坏值报告），不得被当成 generation=0。
        return std::nullopt;
    }
}

std::optional<std::pair<uint64_t, uint64_t>> MetaState::chunkGenerationRecord(
    const std::string &strChunkId) {
    const auto optWatermark = chunkGenerationWatermark(strChunkId);
    if (!optWatermark.has_value()) {
        return std::nullopt;
    }
    return std::make_pair(optWatermark->m_u64Generation, optWatermark->m_u64LastIndex);
}

// 该块已被实际回收的最大代际（max_gc
//
// - §5.7）：无水位键或旧键无该字段一律返回 0。
// - 它只由 delete_chunk/delete_chunks的 apply 在删除真正发生时推进，与"被分配过"（水位/
// 记录）严格区分；这正是预约作废判据要用的语义（只有回收才有否决权）。
uint64_t MetaState::chunkMaxGcGeneration(const std::string &strChunkId) {
    const auto optWatermark = chunkGenerationWatermark(strChunkId);
    return optWatermark.has_value() ? optWatermark->m_u64MaxGc : 0;
}


bool MetaState::allocateChunkGenerations(const std::vector<std::string> &vChunkIds,
                                         uint64_t u64Index,
                                         std::map<std::string, uint64_t> &mapOut,
                                         bool *pbGenerationExhausted) {
    if (pbGenerationExhausted != nullptr) {
        *pbGenerationExhausted = false;
    }
    std::vector<RawWrite> vWrites;
    std::set<std::string> setSeen;
    for (const std::string &strChunkId : vChunkIds) {
        // - 非法/重复的 id 跳过：分配是"尽力而为的提前量"，调用方拿到谁就用谁写入。
        if (!isHexSha256(strChunkId) || !setSeen.insert(strChunkId).second) {
            continue;
        }
        // 重放幂等：如果本块水位记录的 last_index 正是当前日志索引
        //
        // - 说明这条命令已经分配过（只是 lastApplied 尚未持久化）。
        // - 返回存量代际且不写任何键，否则重放会把水位/代际再抬一档，让重放节点与在线节点分叉。
        if (u64Index != 0) {
            if (const auto optStored = chunkGenerationRecord(strChunkId);
                optStored.has_value() && optStored->second == u64Index) {
                mapOut[strChunkId] = optStored->first;
                continue;
            }
        }
        const uint64_t u64Floor = chunkGenerationFloor(strChunkId);
        if (u64Floor == std::numeric_limits<uint64_t>::max()) {
            // - 水位耗尽：确定性业务条件（重放/重试都不会变），不是落盘失败。
            // - 报成落盘失败会让 apply 抛异常、lastApplied 永久停住（同类）。
            if (pbGenerationExhausted != nullptr) {
                *pbGenerationExhausted = true;
            }
            return false;
        }
        const uint64_t u64Next = u64Floor + 1;
        mapOut[strChunkId] = u64Next;
        // - 分配只推进 generation/last_index，原样保留 max_gc（§5.7）：回收水位不能被
        // 分配覆盖，否则预约判据会退回"只看分配"，误拒在本路径复活。max_gc 缺省 0。
        const auto optWatermark = chunkGenerationWatermark(strChunkId);
        const uint64_t u64MaxGc = optWatermark.has_value() ? optWatermark->m_u64MaxGc : 0;
        vWrites.push_back(rawPut(kCfChunks, keyChunkGeneration(strChunkId),
                                 encodeChunkGeneration(u64Next, u64Index, u64MaxGc)));
    }
    if (vWrites.empty()) {
        return true;
    }
    // - 一条命令内所有块的分配同一批落盘：要么都生效，要么都不生效。
    return applyBatch(vWrites);
}

bool MetaState::putChunkAllocatingGeneration(ChunkRecord &record, uint64_t u64Index,
                                             bool *pbReservationStale,
                                             bool *pbGenerationExhausted,
                                             const std::string &strAssemblyRefObjectId,
                                             int nAssemblyRefIndex,
                                             const std::string &strUploadProjectId,
                                             const std::string &strUploadId,
                                             int nUploadPartNumber,
                                             std::string *pstrUploadRejectCode) {
    if (pbReservationStale != nullptr) {
        *pbReservationStale = false;
    }
    if (pbGenerationExhausted != nullptr) {
        *pbGenerationExhausted = false;
    }
    if (pstrUploadRejectCode != nullptr) {
        pstrUploadRejectCode->clear();
    }
    // 重放幂等：同一日志索引已记录过本块的生效代际时
    //
    // - 回填记录并直接成功返回，不写任何键。
    // - 这样"已施加、lastApplied 未持久化"的重放不会再把记录/水位抬高，
    // 也不会重复清墓碑（首次施加时墓碑已与记录同批清除）。
    if (u64Index != 0) {
        if (const auto optStored = chunkGenerationRecord(record.m_strChunkId);
            optStored.has_value() && optStored->second == u64Index) {
            record.m_u64Generation = optStored->first;
            return true;
        }
    }
    const uint64_t u64Floor = chunkGenerationFloor(record.m_strChunkId);
    // - 提交前复核写文件预约（§5.7）：判据 = 预约那一代是否已被实际回收
    // （reservation <= max_gc），而不是"下界是否越过预约"。下界（floor）还含普通 alloc
    // 推进的水位与现有记录，把它们当否决依据会误拒；同内容并发上传时，后到者的 alloc
    // 就会把先到者尚在途的预约判死（性能根因）。真正危险的场景只有一个：预约的那一代
    // 已被 GC 回收，标记为那一代的文件可能已被迟到的删除清掉，绝不能提交为 COMMITTED。
    // - 与记录写入同处一次调用，但真正生效的原子约束由 apply 单线程串行 + 本函数不写任何键
    // 来保证：拒绝时状态机保持不变，调用方重新分配代际后重试。reservation==0 保持旁路。
    const auto optWatermark = chunkGenerationWatermark(record.m_strChunkId);
    const uint64_t u64MaxGc = optWatermark.has_value() ? optWatermark->m_u64MaxGc : 0;
    if (record.m_u64Reservation != 0 && record.m_u64Reservation <= u64MaxGc) {
        if (pbReservationStale != nullptr) {
            *pbReservationStale = true;
        }
        return true;  // 业务拒绝，非落盘失败
    }
    if (u64Floor == std::numeric_limits<uint64_t>::max()) {
        // - 水位耗尽：确定性业务条件（重放/重试都不会变），绝不能报成落盘失败，
        // 否则 apply 停住 lastApplied（同类）。
        if (pbGenerationExhausted != nullptr) {
            *pbGenerationExhausted = true;
        }
        return false;
    }

    // 分片上传的块记录与会话进度必须同批提交
    //
    // - 先在状态机内复核当前会话，再把新增分片写入同一个 WriteBatch；GC 因此看不到“块已提交、
    // 会话仍无进度”的中间状态。
    const bool bUploadProgress = !strUploadProjectId.empty() && !strUploadId.empty() &&
                                 nUploadPartNumber >= 0;
    Json jsUpload;
    bool bUploadPartAlreadyPresent = false;
    if (bUploadProgress) {
        const auto optUpload = getUploadSession(strUploadProjectId, strUploadId);
        if (!optUpload.has_value()) {
            if (pstrUploadRejectCode != nullptr) *pstrUploadRejectCode = "not_found";
            return true;
        }
        try {
            jsUpload = parseJsonStrict(*optUpload, "UploadState");
        } catch (const std::exception &) {
            if (pstrUploadRejectCode != nullptr) *pstrUploadRejectCode = "invalid_state";
            return true;
        }
        if (jsUpload.value("state", std::string()) != "OPEN") {
            if (pstrUploadRejectCode != nullptr) *pstrUploadRejectCode = "invalid_state";
            return true;
        }
        const auto fnReject = [&](const std::string &strCode) {
            if (pstrUploadRejectCode != nullptr) *pstrUploadRejectCode = strCode;
            return true;
        };
        const auto optExpiry = parseRfc3339(jsUpload.value("expires_at", std::string()));
        if (!optExpiry.has_value()) return fnReject("upload_expiry_unknown");
        if (record.m_i64CreatedAtMs <= 0) return fnReject("invalid_request");
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                optExpiry->time_since_epoch()).count() <= record.m_i64CreatedAtMs) {
            return fnReject("upload_expired");
        }
        const uint64_t u64PartSize = jsUpload.value("part_size", uint64_t{0});
        const uint64_t u64Size = jsUpload.value("size", uint64_t{0});
        if (u64PartSize == 0 || record.m_strSha256 != record.m_strChunkId ||
            static_cast<uint64_t>(nUploadPartNumber) > u64Size / u64PartSize) {
            return fnReject("invalid_request");
        }
        const uint64_t u64Offset = static_cast<uint64_t>(nUploadPartNumber) * u64PartSize;
        if (u64Offset >= u64Size ||
            record.m_u64Length != std::min(u64PartSize, u64Size - u64Offset)) {
            return fnReject("invalid_request");
        }
        if (!jsUpload.contains("parts") || !jsUpload["parts"].is_array()) {
            return fnReject("invalid_state");
        }
        for (const auto &jsPart : jsUpload["parts"]) {
            if (jsPart.value("number", -1) != nUploadPartNumber) continue;
            if (jsPart.value("size", uint64_t{0}) == record.m_u64Length &&
                jsPart.value("sha256", std::string()) == record.m_strChunkId) {
                bUploadPartAlreadyPresent = true;
            } else {
                if (pstrUploadRejectCode != nullptr) *pstrUploadRejectCode = "part_conflict";
                return true;
            }
        }
        if (!bUploadPartAlreadyPresent) {
            jsUpload["parts"].push_back({{"number", nUploadPartNumber},
                                          {"size", record.m_u64Length},
                                          {"sha256", record.m_strChunkId}});
        }
    }
    // 分配结果 = max(命令携带的代际, 下界 + 1)
    //
    // - 命令字段（0 = 无声明，也容纳升级前写入的命令/构造用命令）只允许抬高结果，绝不允许回退。
    // - 注意与"提前分配"（allocateChunkGenerations）的关系：提前分配把水位推到 N，
    // 写文件时文件标记为N，而记录在这里拿到 N+1。
    // - 记录≥标记是有意的：删除按 "文件标记 > 待回收代际则拒绝"判定（§11），标记 N ≤ 记录 N+1
    // 时删除照常执行，而在途的、代际更小的旧删除请求会被标记挡住。
    // - 两者不相等不影响正确性。
    record.m_u64Generation = std::max(record.m_u64Generation, u64Floor + 1);
    // 写记录 + 推进逐块水位 + 清墓碑同一批落盘（写入保护现在与记录写入原子）
    //
    // - 崩溃不会留下"记录已写、墓碑还在"或"水位落后于记录"的中间态
    // - 水位带上 last_index，使同一条 put_chunk的重放（同一索引）被识别为已施加；max_gc
    // 原样保留（写入不得改动回收水位，§5.7）。
    std::vector<RawWrite> vWrites = {
        rawPut(kCfChunks, keyChunk(record.m_strChunkId), encodeChunk(record)),
        rawPut(kCfChunks, keyChunkGeneration(record.m_strChunkId),
               encodeChunkGeneration(record.m_u64Generation, u64Index, u64MaxGc))};
    // 写入保护清除墓碑：启用新协议后必须先把墓碑转成同一批的 pending 任务
    //
    // - 否则 "记录已写、墓碑已清、任务没写"会把这一代的副本删除意图彻底丢掉。
    // - 墓碑无法规范化（旧代 0/缺字段/坏副本集合）或同代已有矛盾任务时保留墓碑
    // 它是唯一还承载该意图的载体，清掉就再也推导不出删除范围。
    const auto optTombstone = getChunkGc(record.m_strChunkId);
    if (optTombstone.has_value()) {
        const ChunkGcRetention eRetention = appendChunkGcPendingRetention(
            record.m_strChunkId, *optTombstone, vWrites);
        if (eRetention == ChunkGcRetention::kNotEnabled ||
            eRetention == ChunkGcRetention::kRetained) {
            vWrites.push_back(rawDelete(kCfChunks, keyChunkGc(record.m_strChunkId)));
        }
    }
    // 装配路径随块记录在同一 WriteBatch写两份引用
    //
    // - meta CF 的 `object/<id>/chunk/<index>` ChunkRef 记录（5.4
    // - GC 引用集合的旧来源）与 chunkrefs CF的 chunkref/<id>/o/<obj>/<index> 反向索引（5.3，
    // 点查判定）。
    // - 二者同批、同一次 put_chunk apply，重放以相同键相同值重写，天然幂等。
    // - 索引写由功能标记门控（未启用不写）。
    if (!strAssemblyRefObjectId.empty() && nAssemblyRefIndex >= 0) {
        const uint32_t u32RefIndex = static_cast<uint32_t>(nAssemblyRefIndex);
        vWrites.push_back(rawPut(
            kCfMeta, keyObjectChunk(strAssemblyRefObjectId, u32RefIndex),
            dumpJson({{"index", u32RefIndex},
                      {"chunk_id", record.m_strChunkId},
                      {"length", record.m_u64Length}})));
        // - 同 putObjectWithChunkRefs；v1/v2 任一启用即维护索引键。
        if (chunkRefIndexWriteEnabled()) {
            vWrites.push_back(rawPut(
                kCfChunkRefs,
                keyChunkRefObject(record.m_strChunkId, strAssemblyRefObjectId, u32RefIndex),
                chunkRefObjectValue(strAssemblyRefObjectId, u32RefIndex)));
        }
    }
    if (bUploadProgress) {
        vWrites.push_back(rawPut(kCfMeta, keyUploadSession(strUploadProjectId, strUploadId),
                                 jsUpload.dump()));
        if (chunkRefIndexWriteEnabled()) {
            vWrites.push_back(rawPut(
                kCfChunkRefs,
                keyChunkRefSession(record.m_strChunkId, strUploadProjectId, strUploadId,
                                   static_cast<uint32_t>(nUploadPartNumber)),
                dumpJson({{"owner_kind", kChunkRefOwnerSession},
                          {"project_id", strUploadProjectId},
                          {"upload_id", strUploadId},
                          {"index", nUploadPartNumber}})));
        }
    }
    return applyBatch(vWrites);
}

// 删除块记录 + 落回收墓碑 + 推进 max_gc
//
// - 三者同一 WriteBatch（§5.7）。
// - max_gc 只在删除真正发生时推进（delete_chunk/delete_chunks的 apply），不含 purge_chunk_gc
// 物理删除完成是副本侧事实，状态机内的推进点必须是"可见性终结"点；purge 重复推进冗余（max
// 单调幂等）。
// - 水位 generation/last_index 原样保留：删除命令不带分配语义，改它们会破坏重放幂等（last_index
// 属于最近一次分配/写入命令）。
// - 启用新协议后，同一批里还要有该代际的 pending 任务（appendChunkDeleteWrites
// 内部经保留辅助函数追加）：旧命令新产生的墓碑同样是删除意图，不能只留一个迟早会被清掉的墓碑。
bool MetaState::deleteChunkLeavingTombstone(const std::string &strChunkId,
                                            const std::string &strTombstoneJson,
                                            uint64_t u64DeletedGeneration) {
    std::vector<RawWrite> vWrites;
    (void)appendChunkDeleteWrites(strChunkId, strTombstoneJson, u64DeletedGeneration, vWrites);
    return applyBatch(vWrites);
}

bool MetaState::deleteChunkRaw(const std::string &strChunkId) {
    return deleteRaw(kCfChunks, keyChunk(strChunkId));
}

bool MetaState::putChunkGc(const std::string &strChunkId, const std::string &strValue) {
    return putRaw(kCfChunks, keyChunkGc(strChunkId), strValue);
}

std::optional<std::string> MetaState::getChunkGc(const std::string &strChunkId) {
    return readRaw(kCfChunks, keyChunkGc(strChunkId));
}

bool MetaState::deleteChunkGc(const std::string &strChunkId) {
    return deleteRaw(kCfChunks, keyChunkGc(strChunkId));
}

std::vector<MetaState::RawEntry> MetaState::listChunkGc() {
    return scanGenericWithKeys(kCfChunks, kPrefixChunkGc);
}

// - 跨节点 GC：启用标记、逐代任务、保留辅助函数与批量写集

// - 标记值编码：{"enabled":bool}。字段名只有一处产出（读写共用），避免写方/读方漂移
// 让标记静默读成"未启用"（那会让保留辅助函数整段失效）。
std::string MetaState::encodeChunkGcV2FlagValue(bool bEnabled) {
    return dumpJson({{"enabled", bEnabled}});
}

bool MetaState::chunkGcV2Enabled() {
    const auto optRaw = readRaw(kCfMeta, keyChunkGcV2Feature());
    if (!optRaw.has_value()) {
        // - 键缺失 = 未启用（旧 v2/v3 快照与全新库都落到历史语义）。
        return false;
    }
    try {
        return parseJsonStrict(*optRaw, "chunk_gc_v2 flag").value("enabled", false);
    } catch (const std::exception &) {
        // - 损坏同样按未启用：保守方向是保留历史语义，绝不把读不出的标记当已启用。
        return false;
    }
}

bool MetaState::setChunkGcV2Flag(bool bEnabled) {
    return putRaw(kCfMeta, keyChunkGcV2Feature(), encodeChunkGcV2FlagValue(bEnabled));
}

std::optional<std::string> MetaState::getChunkGcPending(const std::string &strChunkId,
                                                        uint64_t u64Generation) {
    return readRaw(kCfChunks, keyChunkGcPending(strChunkId, u64Generation));
}

bool MetaState::deleteChunkGcPending(const std::string &strChunkId, uint64_t u64Generation) {
    return deleteRaw(kCfChunks, keyChunkGcPending(strChunkId, u64Generation));
}

std::vector<MetaState::RawEntry> MetaState::listChunkGcPendingForChunk(
    const std::string &strChunkId) {
    // - 键尾是 be64：字典序 == 代际数值序，因此"按块前缀扫描"即"按代际升序"，
    // 回填/完成可以直接用最后一条键做游标，不需要把代际解码后重排。
    return scanGenericWithKeys(kCfChunks, keyChunkGcPendingPrefix(strChunkId));
}

bool MetaState::listAllChunkGcPending(std::vector<RawEntry> &vOut) {
    // - 失败必须可区分（返回 false 并清空）：观测与完成循环都不能把"读不到"当成
    // "没有积压"；前者会把告警压成 0，后者会让任务永远不被消费。
    return scanGenericWithKeysChecked(kCfChunks, kPrefixChunkGcPending, vOut);
}

// - 退出路径：回填分页、迁移核对与不可规范化墓碑的退出路径

namespace {
// - 墓碑 → 任务的完整投影复核（回填/核对/处置共用一份判据）。返回 false 时 strReason
// 说明是哪一类不可规范化：坏 JSON、缺字段、代际 0（旧墓碑）、未知字段、坏副本集合。
bool projectChunkGcTombstoneForMigration(const std::string &strChunkId,
                                        const std::string &strTombstoneValue,
                                        ChunkGcTask &taskOut, std::string &strReason) {
    taskOut = ChunkGcTask();
    strReason.clear();
    try {
        const Json jsTombstone = parseJsonStrict(strTombstoneValue, "chunkgc tombstone");
        if (!chunkGcTombstoneProjection(jsTombstone, taskOut, &strReason)) {
            return false;
        }
    } catch (const std::exception &) {
        strReason = "bad_json";
        return false;
    }
    // - 键与值必须指同一块：value 里的 chunk_id 与键不符属于损坏，不能拿它当"这一块的"
    // 任务（否则回填会按一条错位墓碑给另一块写清理任务）。
    if (taskOut.m_strChunkId != strChunkId) {
        strReason = "chunk_id_mismatch";
        return false;
    }
    return true;
}

// - 完整墓碑值的 SHA-256：供人工核对"处置的就是现场这一条"（不输出墓碑正文）。
std::string chunkGcTombstoneValueDigest(const std::string &strTombstoneValue) {
    return sha256Hex(strTombstoneValue);
}

// - 脱敏 chunk_id：保留前 8 位十六进制 + 原长度，绝不打印完整内容哈希。
std::string maskChunkIdForAudit(const std::string &strChunkId) {
    if (strChunkId.size() <= 8) {
        return std::string("<short:") + std::to_string(strChunkId.size()) + ">";
    }
    return strChunkId.substr(0, 8) + "…(" + std::to_string(strChunkId.size()) + ")";
}

// - 从墓碑原文里取展示用字段（不做语义推断：字段缺失/类型错就是缺失/0，绝不补默认
// 代际）。处置记录只表达"现场那条墓碑长什么样"，不据此构造任何删除范围。
struct RawTombstoneFields {
    uint64_t m_u64Generation = 0;
    bool m_bHasGeneration = false;
    int64_t m_i64DeletedAtMs = 0;
    bool m_bHasDeletedAt = false;
    uint64_t m_u64ReplicaCount = 0;
    Json m_jsReplicaNodes = Json::array();
};
RawTombstoneFields readRawTombstoneFields(const std::string &strTombstoneValue) {
    RawTombstoneFields fields;
    Json jsTombstone;
    try {
        jsTombstone = parseJsonStrict(strTombstoneValue, "chunkgc tombstone");
    } catch (const std::exception &) {
        return fields;
    }
    if (!jsTombstone.is_object()) {
        return fields;
    }
    if (const auto iterGeneration = jsTombstone.find("generation");
        iterGeneration != jsTombstone.end() && iterGeneration->is_number_unsigned()) {
        fields.m_u64Generation = iterGeneration->get<uint64_t>();
        fields.m_bHasGeneration = true;
    }
    if (const auto iterDeletedAt = jsTombstone.find("deleted_at_ms");
        iterDeletedAt != jsTombstone.end() && iterDeletedAt->is_number_integer()) {
        fields.m_i64DeletedAtMs = iterDeletedAt->get<int64_t>();
        fields.m_bHasDeletedAt = true;
    }
    if (const auto iterReplicas = jsTombstone.find("replica_nodes");
        iterReplicas != jsTombstone.end() && iterReplicas->is_array()) {
        fields.m_u64ReplicaCount = iterReplicas->size();
        bool bAllStrings = true;
        for (const Json &jsNode : *iterReplicas) {
            if (!jsNode.is_string()) {
                bAllStrings = false;
                break;
            }
        }
        if (bAllStrings) {
            fields.m_jsReplicaNodes = *iterReplicas;
        }
    }
    return fields;
}
}  // namespace

MetaState::ChunkGcTombstonePage MetaState::scanChunkGcTombstonePage(
    const std::string &strAfterKey, size_t nMaxEntries) {
    MetastateMutexLock lkGuard(m_upImpl->m_mtx);
    ChunkGcTombstonePage page;
    if (m_upImpl->m_bFailNextScan) {
        m_upImpl->m_bFailNextScan = false;
        return page;  // m_bOk=false：读不到 ≠ 已经扫尽
    }
    if (nMaxEntries == 0) {
        page.m_bOk = true;
        page.m_bHasMore = true;  // 上限为 0 视为立即触顶（与既有分页同向）
        return page;
    }
    const std::string strPrefix = kPrefixChunkGc;
    // - 起始位置：有游标时从它的下一个键开始（排他续扫）；游标不属于本前缀则忽略，
    // 从头开始（换 Leader/重启后从头开始是允许的，回填按完整值 CAS 幂等）。
    std::string strSeek = strPrefix;
    bool bSkipExact = false;
    if (!strAfterKey.empty() &&
        strAfterKey.compare(0, strPrefix.size(), strPrefix) == 0) {
        strSeek = strAfterKey;
        bSkipExact = true;
    }
    std::unique_ptr<rocksdb::Iterator> upIter(
        m_upImpl->m_upDb->NewIterator(rocksdb::ReadOptions(), handleFor(kCfChunks)));
    for (upIter->Seek(strSeek); upIter->Valid(); upIter->Next()) {
        const rocksdb::Slice key = upIter->key();
        if (!key.starts_with(strPrefix)) {
            break;
        }
        const std::string strKey = key.ToString();
        if (bSkipExact && strKey == strAfterKey) {
            continue;
        }
        if (page.m_vEntries.size() >= nMaxEntries) {
            page.m_bHasMore = true;  // 还有下一条未读：调用方下轮从最后一条续扫
            break;
        }
        ++m_upImpl->m_u64ScanEntries;  // 测试缝：每访问一个键计一次
        page.m_vEntries.push_back(RawEntry{strKey, upIter->value().ToString()});
    }
    if (!upIter->status().ok()) {
        // - 迭代器中途出错：结果不完整。清空并保持 m_bOk=false；绝不能把"部分页"或
        // "空页"当成"扫尽/没有剩余"，那会让核对把未迁移的墓碑报成 0。
        page.m_vEntries.clear();
        page.m_bHasMore = false;
        return page;
    }
    page.m_bOk = true;
    return page;
}

MetaState::ChunkGcMigrationCounts MetaState::countChunkGcMigration() {
    ChunkGcMigrationCounts counts;
    std::vector<RawEntry> vPending;
    if (!listAllChunkGcPending(vPending)) {
        return counts;  // m_bOk=false：读不到任务就不能断言"剩余为 0"
    }
    counts.m_u64PendingTasks = vPending.size();
    // - 逐页扫描：与回填同一游标语义（复制墓碑键顺序、排他续扫），全量覆盖后才下结论。
    std::string strAfter;
    while (true) {
        const ChunkGcTombstonePage page = scanChunkGcTombstonePage(strAfter, 256);
        if (!page.m_bOk) {
            return counts;
        }
        for (const RawEntry &entry : page.m_vEntries) {
            ++counts.m_u64Tombstones;
            std::string strChunkId;
            if (!decodeChunkGcTombstoneKey(entry.m_strKey, strChunkId)) {
                // - 坏键（不是 chunkgc/<64 hex>）：无法归属到任何块，按不可规范化计入，
                // 留给审计（不能靠"猜块 id"回填）。
                ++counts.m_u64Unrepresentable;
                continue;
            }
            ChunkGcTask task;
            std::string strReason;
            if (!projectChunkGcTombstoneForMigration(strChunkId, entry.m_strValue, task,
                                                    strReason)) {
                ++counts.m_u64Unrepresentable;
                continue;
            }
            const std::string strPendingValue = encodeChunkGcTaskValue(task);
            const auto optExisting = getChunkGcPending(strChunkId, task.m_u64Generation);
            if (!strPendingValue.empty() && optExisting.has_value() &&
                *optExisting == strPendingValue) {
                ++counts.m_u64Migrated;
            } else {
                // - 任务缺失，或同代任务值与墓碑投影不同（矛盾）：都还在"未迁移"里
                // - 核对必须把它们暴露出来，不能因为"有个任务键"就算已迁移。
                ++counts.m_u64Remaining;
            }
        }
        if (!page.m_bHasMore || page.m_vEntries.empty()) {
            break;
        }
        strAfter = page.m_vEntries.back().m_strKey;
    }
    counts.m_bOk = true;
    return counts;
}

std::vector<MetaState::ChunkGcTombstoneAuditEntry>
MetaState::auditUnrepresentableChunkGcTombstones(size_t nMaxEntries, bool *pbTruncated,
                                                 bool *pbOk) {
    std::vector<ChunkGcTombstoneAuditEntry> vOut;
    if (pbTruncated != nullptr) {
        *pbTruncated = false;
    }
    if (pbOk != nullptr) {
        *pbOk = false;
    }
    std::string strAfter;
    uint64_t u64Seen = 0;
    while (true) {
        const ChunkGcTombstonePage page = scanChunkGcTombstonePage(strAfter, 256);
        if (!page.m_bOk) {
            return vOut;  // 读不到：审计未完成（调用方不得据此宣称"没有这类墓碑"）
        }
        for (const RawEntry &entry : page.m_vEntries) {
            std::string strChunkId;
            ChunkGcTask task;
            std::string strReason;
            bool bRepresentable = false;
            bool bKeyOk = decodeChunkGcTombstoneKey(entry.m_strKey, strChunkId);
            if (bKeyOk) {
                bRepresentable =
                    projectChunkGcTombstoneForMigration(strChunkId, entry.m_strValue, task,
                                                       strReason);
            } else {
                strReason = "bad_tombstone_key";
            }
            if (bRepresentable) {
                continue;
            }
            ++u64Seen;
            if (vOut.size() >= nMaxEntries) {
                if (pbTruncated != nullptr) {
                    *pbTruncated = true;
                }
                continue;  // 继续扫到末尾只为得到准确的 truncated / 读取错误结论
            }
            const RawTombstoneFields fields = readRawTombstoneFields(entry.m_strValue);
            ChunkGcTombstoneAuditEntry audit;
            audit.m_strChunkIdMasked =
                bKeyOk ? maskChunkIdForAudit(strChunkId) : std::string("<bad_key>");
            audit.m_strReason = strReason;
            audit.m_u64Generation = fields.m_u64Generation;
            audit.m_bHasDeletedAt = fields.m_bHasDeletedAt;
            audit.m_u64ReplicaCount = fields.m_u64ReplicaCount;
            audit.m_strValueSha256 = chunkGcTombstoneValueDigest(entry.m_strValue);
            vOut.push_back(std::move(audit));
        }
        if (!page.m_bHasMore || page.m_vEntries.empty()) {
            break;
        }
        strAfter = page.m_vEntries.back().m_strKey;
    }
    if (pbOk != nullptr) {
        *pbOk = true;
    }
    return vOut;
}

MetaState::ChunkGcDisposalOutcome MetaState::disposeChunkGcTombstone(
    const std::string &strChunkId, const std::string &strExpectedTombstone,
    const std::string &strAction, const std::string &strReason, int64_t i64DisposedAtMs) {
    // - 动作必须显式且只有这两种：既不是"顺手删墓碑"，也不是"猜一个删除范围"。
    if (strAction != "delete" && strAction != "quarantine") {
        return ChunkGcDisposalOutcome::kBadAction;
    }
    const auto optCurrent = getChunkGc(strChunkId);
    if (!optCurrent.has_value()) {
        // - 幂等重放：墓碑已不在，但若处置记录正是"现场这条值"，这就是同一条命令的重放
        // （Raft 重放/换 Leader 重试），按已处置返回，不重复写也不报失败。
        const auto optRecord = getChunkGcDisposalRecord(strChunkId);
        if (optRecord.has_value()) {
            try {
                const Json jsRecord = parseJsonStrict(*optRecord, "chunkgc disposed");
                if (jsRecord.value("tombstone_sha256", std::string()) ==
                    chunkGcTombstoneValueDigest(strExpectedTombstone)) {
                    return ChunkGcDisposalOutcome::kApplied;
                }
            } catch (const std::exception &) {
                // - 记录损坏：不能据此断言"已处置"，落到 kNotFound。
            }
        }
        return ChunkGcDisposalOutcome::kNotFound;
    }
    if (*optCurrent != strExpectedTombstone) {
        // - 完整值 CAS：墓碑变了说明现场已不是人工确认时看的那一条，绝不按旧确认处置。
        return ChunkGcDisposalOutcome::kChanged;
    }
    ChunkGcTask task;
    std::string strProjectionReason;
    if (projectChunkGcTombstoneForMigration(strChunkId, *optCurrent, task,
                                            strProjectionReason)) {
        // - 可规范化的墓碑不能被人工丢弃：它指向真实的一代与副本集合，丢弃就等于
        // 静默放弃一次清理义务。这类墓碑必须走回填（回填会原样保留 deleted_at/副本集合）。
        return ChunkGcDisposalOutcome::kRepresentable;
    }
    const RawTombstoneFields fields = readRawTombstoneFields(*optCurrent);
    // - 只读处置记录（meta CF，与墓碑/任务分 CF）：证据留在状态机里，GC/回填/完成都不
    // 认领这个键族。时间与原因来自命令，apply 不读时钟；不写入任何块文件/副本信息推断。
    const Json jsRecord = {{"action", strAction},
                           {"chunk_id", strChunkId},
                           {"deleted_at_ms", fields.m_i64DeletedAtMs},
                           {"deleted_at_known", fields.m_bHasDeletedAt},
                           {"disposed_at_ms", i64DisposedAtMs},
                           {"generation", fields.m_u64Generation},
                           {"generation_known", fields.m_bHasGeneration},
                           // - operator_reason：人工确认时给出的处置理由（来自命令，不是
                           // apply 猜的）；reason 是"为什么这条墓碑不可规范化"的机器判据。
                           {"operator_reason", strReason},
                           {"reason", strProjectionReason},
                           {"replica_nodes", fields.m_jsReplicaNodes},
                           {"schema", 1},
                           {"tombstone_sha256", chunkGcTombstoneValueDigest(*optCurrent)}};
    std::vector<RawWrite> vWrites;
    vWrites.push_back(rawPut(kCfMeta, keyChunkGcDisposed(strChunkId), dumpJson(jsRecord)));
    // 两种动作都删除墓碑：墓碑本身是"未知清理义务"的载体
    //
    // - 它不能被回填（不可规范化），也不能被新协议的完成命令消费
    // 留着只会永久滞留并把积压指标钉住。
    // - 区别只在记录里的 action 表达人工选择了哪种处置（删除 vs 转为只读记录）。
    // - 不删任何块文件。
    vWrites.push_back(rawDelete(kCfChunks, keyChunkGc(strChunkId)));
    return applyBatch(vWrites) ? ChunkGcDisposalOutcome::kApplied
                              : ChunkGcDisposalOutcome::kStorageFailure;
}

std::optional<std::string> MetaState::getChunkGcDisposalRecord(const std::string &strChunkId) {
    return readRaw(kCfMeta, keyChunkGcDisposed(strChunkId));
}

std::optional<std::string> MetaState::chunkRecordValueDigest(const std::string &strChunkId) {
    // - 对原始存储值取摘要：重新编码再取摘要会让"值变了但重编码后相同"的情形假通过，
    // 而 expected_record_digest 要判的正是"调用方看到的那份记录还在不在"。
    const auto optRaw = readRaw(kCfChunks, keyChunk(strChunkId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return sha256Hex(*optRaw);
}

ChunkGcRetention MetaState::appendChunkGcPendingRetention(
    const std::string &strChunkId, const std::string &strTombstoneValue,
    std::vector<RawWrite> &vWrites) {
    // - 标记未启用：历史语义逐字节不变（不追加任何键，调用方的墓碑删除/覆盖照旧）。
    if (!chunkGcV2Enabled()) {
        return ChunkGcRetention::kNotEnabled;
    }
    ChunkGcTask task;
    std::string strReason;
    try {
        const Json jsTombstone = parseJsonStrict(strTombstoneValue, "chunkgc tombstone");
        if (!chunkGcTombstoneProjection(jsTombstone, task, &strReason)) {
            // - 旧代（generation=0）、缺字段、未知字段、坏副本集合：不能据此推断删除范围，
            // 留作未迁移告警与审计，调用方不得删墓碑。
            logWarn("engine.chunk_gc_retention_unrepresentable",
                    {{"node_id", m_strNodeId}, {"chunk_id", strChunkId}, {"reason", strReason}});
            return ChunkGcRetention::kUnrepresentable;
        }
    } catch (const std::exception &) {
        logWarn("engine.chunk_gc_retention_unrepresentable",
                {{"node_id", m_strNodeId}, {"chunk_id", strChunkId}, {"reason", "bad_json"}});
        return ChunkGcRetention::kUnrepresentable;
    }
    if (task.m_strChunkId != strChunkId) {
        // - 墓碑里的 chunk_id 与键不符：损坏，不能拿它当"这一块的"任务。
        logWarn("engine.chunk_gc_retention_unrepresentable",
                {{"node_id", m_strNodeId}, {"chunk_id", strChunkId},
                 {"reason", "chunk_id_mismatch"}});
        return ChunkGcRetention::kUnrepresentable;
    }
    const std::string strPendingValue = encodeChunkGcTaskValue(task);
    if (strPendingValue.empty()) {
        logWarn("engine.chunk_gc_retention_unrepresentable",
                {{"node_id", m_strNodeId}, {"chunk_id", strChunkId}, {"reason", "encode_failed"}});
        return ChunkGcRetention::kUnrepresentable;
    }
    if (const auto optExisting = getChunkGcPending(strChunkId, task.m_u64Generation);
        optExisting.has_value()) {
        if (*optExisting == strPendingValue) {
            return ChunkGcRetention::kRetained;  // 同值幂等：无需重复写
        }
        // - 同代已有矛盾任务：保留现状并报错，绝不覆盖副本集合（否则删谁的副本由后写者决定）。
        logWarn("engine.chunk_gc_pending_conflict",
                {{"node_id", m_strNodeId},
                 {"chunk_id", strChunkId},
                 {"generation", task.m_u64Generation}});
        return ChunkGcRetention::kConflict;
    }
    vWrites.push_back(rawPut(kCfChunks,
                             keyChunkGcPending(strChunkId, task.m_u64Generation),
                             strPendingValue));
    return ChunkGcRetention::kRetained;
}

ChunkGcRetention MetaState::appendChunkDeleteWrites(const std::string &strChunkId,
                                                    const std::string &strTombstoneValue,
                                                    uint64_t u64DeletedGeneration,
                                                    std::vector<RawWrite> &vWrites) {
    // - 保留意图必须与其余业务写同一批：先让辅助函数把 pending 追加进本批，再追加
    // 墓碑/删记录/水位；批内键互不重叠，顺序只为可读性。
    const ChunkGcRetention eRetention =
        appendChunkGcPendingRetention(strChunkId, strTombstoneValue, vWrites);
    const auto optWatermark = chunkGenerationWatermark(strChunkId);
    const uint64_t u64Generation = optWatermark.has_value() ? optWatermark->m_u64Generation : 0;
    const uint64_t u64LastIndex = optWatermark.has_value() ? optWatermark->m_u64LastIndex : 0;
    const uint64_t u64MaxGcOld = optWatermark.has_value() ? optWatermark->m_u64MaxGc : 0;
    // - max(a, b) 单调收敛：重放推进到同一值，天然幂等（与"墓碑重写同值"同性质）。
    const uint64_t u64MaxGcNew = std::max(u64MaxGcOld, u64DeletedGeneration);
    vWrites.push_back(rawPut(kCfChunks, keyChunkGc(strChunkId), strTombstoneValue));
    vWrites.push_back(rawDelete(kCfChunks, keyChunk(strChunkId)));
    vWrites.push_back(rawPut(kCfChunks, keyChunkGeneration(strChunkId),
                             encodeChunkGeneration(u64Generation, u64LastIndex, u64MaxGcNew)));
    return eRetention;
}

MetaState::ChunkGcWriteOutcome MetaState::applyChunkGcDeletes(
    const std::vector<ChunkGcDeleteWrite> &vItems) {
    // - 矛盾任务必须在落盘前逐项检查：只要有一项与已有任务冲突，整批不写，
    // 绝不留下"删了元数据却没写任务"的半状态。
    for (const ChunkGcDeleteWrite &item : vItems) {
        const auto optExisting = getChunkGcPending(item.m_strChunkId, item.m_u64Generation);
        if (optExisting.has_value() && *optExisting != item.m_strPendingValue) {
            logWarn("engine.chunk_gc_pending_conflict",
                    {{"node_id", m_strNodeId},
                     {"chunk_id", item.m_strChunkId},
                     {"generation", item.m_u64Generation}});
            return ChunkGcWriteOutcome::kConflict;
        }
    }
    std::vector<RawWrite> vWrites;
    for (const ChunkGcDeleteWrite &item : vItems) {
        const auto optWatermark = chunkGenerationWatermark(item.m_strChunkId);
        const uint64_t u64Generation = optWatermark.has_value() ? optWatermark->m_u64Generation : 0;
        const uint64_t u64LastIndex = optWatermark.has_value() ? optWatermark->m_u64LastIndex : 0;
        const uint64_t u64MaxGcOld = optWatermark.has_value() ? optWatermark->m_u64MaxGc : 0;
        vWrites.push_back(rawPut(kCfChunks, keyChunkGc(item.m_strChunkId),
                                 item.m_strTombstoneValue));
        vWrites.push_back(rawDelete(kCfChunks, keyChunk(item.m_strChunkId)));
        // - max_gc 的推进点仍是元数据实际删除（这里），不提前到副本确认。
        vWrites.push_back(
            rawPut(kCfChunks, keyChunkGeneration(item.m_strChunkId),
                   encodeChunkGeneration(u64Generation, u64LastIndex,
                                         std::max(u64MaxGcOld, item.m_u64Generation))));
        vWrites.push_back(rawPut(kCfChunks,
                                 keyChunkGcPending(item.m_strChunkId, item.m_u64Generation),
                                 item.m_strPendingValue));
    }
    if (vWrites.empty()) {
        return ChunkGcWriteOutcome::kApplied;
    }
    return applyBatch(vWrites) ? ChunkGcWriteOutcome::kApplied
                               : ChunkGcWriteOutcome::kStorageFailure;
}

MetaState::ChunkGcWriteOutcome MetaState::applyChunkGcBackfill(
    const std::vector<ChunkGcBackfillWrite> &vItems) {
    for (const ChunkGcBackfillWrite &item : vItems) {
        const auto optExisting = getChunkGcPending(item.m_strChunkId, item.m_u64Generation);
        if (optExisting.has_value() && *optExisting != item.m_strPendingValue) {
            // - 同代矛盾：保留现状并报错，不清墓碑（墓碑仍是唯一可信的代理意图）。
            logWarn("engine.chunk_gc_pending_conflict",
                    {{"node_id", m_strNodeId},
                     {"chunk_id", item.m_strChunkId},
                     {"generation", item.m_u64Generation}});
            return ChunkGcWriteOutcome::kConflict;
        }
    }
    std::vector<RawWrite> vWrites;
    for (const ChunkGcBackfillWrite &item : vItems) {
        vWrites.push_back(rawPut(kCfChunks,
                                 keyChunkGcPending(item.m_strChunkId, item.m_u64Generation),
                                 item.m_strPendingValue));
        // - 任务与墓碑清理由同一批完成：不存在"墓碑已清、任务未写"的窗口。
        vWrites.push_back(rawDelete(kCfChunks, keyChunkGc(item.m_strChunkId)));
    }
    if (vWrites.empty()) {
        return ChunkGcWriteOutcome::kApplied;
    }
    return applyBatch(vWrites) ? ChunkGcWriteOutcome::kApplied
                               : ChunkGcWriteOutcome::kStorageFailure;
}

bool MetaState::applyChunkGcCompletion(const std::string &strChunkId, uint64_t u64Generation,
                                       bool bDeleteTombstone) {
    std::vector<RawWrite> vWrites = {
        rawDelete(kCfChunks, keyChunkGcPending(strChunkId, u64Generation))};
    if (bDeleteTombstone) {
        vWrites.push_back(rawDelete(kCfChunks, keyChunkGc(strChunkId)));
    }
    return applyBatch(vWrites);
}

std::optional<ChunkRecord> MetaState::getChunk(const std::string &strChunkId) {
    const auto optRaw = readRaw(kCfChunks, keyChunk(strChunkId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return decodeChunk(*optRaw);
}

// - 节点

bool MetaState::putNode(const NodeRecord &record) {
    return putRaw(kCfMeta, keyNode(record.m_strNodeId), encodeNode(record));
}

std::optional<NodeRecord> MetaState::getNode(const std::string &strNodeId) {
    const auto optRaw = readRaw(kCfMeta, keyNode(strNodeId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return decodeNode(*optRaw);
}

std::vector<NodeRecord> MetaState::listNodes() {
    std::vector<NodeRecord> vOut;
    for (const std::string &strRaw : scanRaw(kCfMeta, std::string(kPrefixNode))) {
        const auto optRecord = decodeNode(strRaw);
        if (optRecord.has_value()) {
            vOut.push_back(*optRecord);
        }
    }
    return vOut;
}

// - 任务

bool MetaState::putTask(const TaskRecord &record) {
    return putRaw(kCfTasks, keyTask(record.m_strTaskId), encodeTask(record));
}

bool MetaState::deleteTask(const std::string &strTaskId) {
    return deleteRaw(kCfTasks, keyTask(strTaskId));
}

std::optional<TaskRecord> MetaState::getTask(const std::string &strTaskId) {
    const auto optRaw = readRaw(kCfTasks, keyTask(strTaskId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return decodeTask(*optRaw);
}

std::vector<TaskRecord> MetaState::listTasks(TaskState eState, int nLimit) {
    std::vector<TaskRecord> vOut;
    for (const std::string &strRaw : scanRaw(kCfTasks, std::string(kPrefixTask))) {
        const auto optRecord = decodeTask(strRaw);
        if (!optRecord.has_value() || optRecord->m_eState != eState) {
            continue;
        }
        vOut.push_back(*optRecord);
        if (static_cast<int>(vOut.size()) >= nLimit) {
            break;
        }
    }
    return vOut;
}

// - 批量原子写（批量原子写）

const std::string &MetaState::cfMeta() {
    static const std::string strCf(kCfMeta);
    return strCf;
}

const std::string &MetaState::cfTasks() {
    static const std::string strCf(kCfTasks);
    return strCf;
}

const std::string &MetaState::cfIdempotency() {
    static const std::string strCf(kCfIdempotency);
    return strCf;
}

const std::string &MetaState::cfChunkRefs() {
    static const std::string strCf(kCfChunkRefs);
    return strCf;
}

const std::string &MetaState::cfChunks() {
    static const std::string strCf(kCfChunks);
    return strCf;
}

// - 反向索引功能标记
// 值形如 {"enabled":true,"backfill_complete":true}；键缺失按"全 false"处理（旧快照/
// 全新库）。apply 内不读时钟/配置，只读状态机自身的键，因此判定是确定的。
namespace {
// - 值编码统一走 MetaState::encodeChunkRefIndexFlagValue（单一来源，见头文件说明）。
std::string encodeChunkRefIndexFlag(bool bEnabled, bool bBackfillComplete) {
    return MetaState::encodeChunkRefIndexFlagValue(bEnabled, bBackfillComplete);
}
// - 容错解析：键缺失/损坏一律返回 (false, false)；未启用是保守方向（不写索引、点查
// 判定退化到全量复核，绝不因标记损坏而误用未就绪的索引）。
std::pair<bool, bool> decodeChunkRefIndexFlag(const std::optional<std::string> &optRaw) {
    if (!optRaw.has_value()) {
        return {false, false};
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "chunkref_index flag");
        return {js.value("enabled", false), js.value("backfill_complete", false)};
    } catch (const std::exception &) {
        return {false, false};
    }
}
}  // namespace

bool MetaState::chunkRefIndexEnabled() {
    return decodeChunkRefIndexFlag(readRaw(kCfMeta, keyChunkRefIndexFeature())).first;
}

bool MetaState::chunkRefIndexBackfillComplete() {
    return decodeChunkRefIndexFlag(readRaw(kCfMeta, keyChunkRefIndexFeature())).second;
}

bool MetaState::chunkRefIndexReady() {
    const auto [bEnabled, bBackfill] =
        decodeChunkRefIndexFlag(readRaw(kCfMeta, keyChunkRefIndexFeature()));
    // - 就绪 = 启用且回填完成。裁决：回填和审计通过前不得启用只查索引的判定。
    return bEnabled && bBackfill;
}

std::string MetaState::encodeChunkRefIndexFlagValue(bool bEnabled, bool bBackfillComplete) {
    return dumpJson({{"enabled", bEnabled}, {"backfill_complete", bBackfillComplete}});
}

bool MetaState::setChunkRefIndexFlag(bool bEnabled, bool bBackfillComplete) {
    return putRaw(kCfMeta, keyChunkRefIndexFeature(),
                  encodeChunkRefIndexFlag(bEnabled, bBackfillComplete));
}

// - 反向索引 schema v2（§4.1）
namespace {
std::string encodeChunkRefIndexV2Flag(bool bEnabled, uint64_t u64Generation,
                                      bool bBackfillComplete) {
    return dumpJson({{"enabled", bEnabled},
                     {"generation", u64Generation},
                     {"backfill_complete", bBackfillComplete}});
}
// - 容错解析：键缺失/损坏一律按"未启用 + 代次 0 + 未完成"。未启用是保守方向；点查退回
// 权威引用全量复核，绝不会因为标记读不出来就把未完成的索引当成完整。
MetaState::ChunkRefIndexV2Flag decodeChunkRefIndexV2Flag(const std::optional<std::string> &optRaw) {
    MetaState::ChunkRefIndexV2Flag flag;
    if (!optRaw.has_value()) {
        return flag;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "chunkref_index_v2 flag");
        flag.m_bEnabled = js.value("enabled", false);
        flag.m_u64Generation = js.value("generation", 0ULL);
        flag.m_bBackfillComplete = js.value("backfill_complete", false);
    } catch (const std::exception &) {
        return MetaState::ChunkRefIndexV2Flag();
    }
    return flag;
}
}  // namespace

MetaState::ChunkRefIndexV2Flag MetaState::chunkRefIndexV2Flag() {
    return decodeChunkRefIndexV2Flag(readRaw(kCfMeta, keyChunkRefIndexV2Feature()));
}

bool MetaState::chunkRefIndexV2Ready() {
    const ChunkRefIndexV2Flag flag = chunkRefIndexV2Flag();
    // - 点查判定的唯一依据：当前 schema 且当前代次都已启用并完成。代次 0 视为未启用
    // （启用命令必须显式携带 >=1 的代次），避免"缺字段的旧键"被当成有效完成证明。
    return flag.m_bEnabled && flag.m_bBackfillComplete && flag.m_u64Generation > 0;
}

bool MetaState::chunkRefIndexWriteEnabled() {
    // - 派生写规则：两个标记任一启用即维护索引键。键布局与 v1 相同；标记只决定"哪一代
    // 的完成证明可信"，因此 v2 启用后即使 v1 未启用，写路径也必须立即维护索引。
    return chunkRefIndexEnabled() || chunkRefIndexV2Flag().m_bEnabled;
}

bool MetaState::setChunkRefIndexV2Flag(bool bEnabled, uint64_t u64Generation,
                                       bool bBackfillComplete) {
    return putRaw(kCfMeta, keyChunkRefIndexV2Feature(),
                  encodeChunkRefIndexV2Flag(bEnabled, u64Generation, bBackfillComplete));
}

// - safe_blob_gc 功能标记
namespace {
// - 值形如 {"enabled":true}；容错解析与索引标记同向：键缺失/损坏一律视为未启用。
// - 未启用是保守方向；旧删除命令仍走历史语义、Manifest / 发布复核不启用，绝不会因为
// 标记读不出来就把新判据当成已生效（也可能反过来：把新判据当未生效）。
bool decodeSafeBlobGcFlag(const std::optional<std::string> &optRaw) {
    if (!optRaw.has_value()) {
        return false;
    }
    try {
        return parseJsonStrict(*optRaw, "safe_blob_gc flag").value("enabled", false);
    } catch (const std::exception &) {
        return false;
    }
}
}  // namespace

bool MetaState::safeBlobGcEnabled() {
    return decodeSafeBlobGcFlag(readRaw(kCfMeta, keySafeBlobGcFeature()));
}

std::string MetaState::encodeSafeBlobGcFlagValue(bool bEnabled) {
    return dumpJson({{"enabled", bEnabled}});
}

bool MetaState::setSafeBlobGcFlag(bool bEnabled) {
    return putRaw(kCfMeta, keySafeBlobGcFeature(), encodeSafeBlobGcFlagValue(bEnabled));
}

// - resumable_upload_assembly 功能标记（§6.1–§6.3）
namespace {
// - 值形如 {"enabled":true}；与其它复制功能标记同向：键缺失/损坏一律视为未启用。
// - 这个方向是安全的：读不出来时按旧语义处理（begin_assemble 无代次、到期只在维护循环
// 裁决），绝不会把"装配所有权只由专用命令推进"当成已生效；启用边界只能由 cv=3 的
// 启用命令在复制日志里建立。
bool decodeResumableUploadAssemblyFlag(const std::optional<std::string> &optRaw) {
    if (!optRaw.has_value()) {
        return false;
    }
    try {
        return parseJsonStrict(*optRaw, "resumable_upload_assembly flag")
            .value("enabled", false);
    } catch (const std::exception &) {
        return false;
    }
}
}  // namespace

bool MetaState::resumableUploadAssemblyEnabled() {
    return decodeResumableUploadAssemblyFlag(
        readRaw(kCfMeta, keyResumableUploadAssemblyFeature()));
}

std::string MetaState::encodeResumableUploadAssemblyFlagValue(bool bEnabled) {
    return dumpJson({{"enabled", bEnabled}});
}

bool MetaState::setResumableUploadAssemblyFlag(bool bEnabled) {
    return putRaw(kCfMeta, keyResumableUploadAssemblyFeature(),
                  encodeResumableUploadAssemblyFlagValue(bEnabled));
}

}  // namespace engine
}  // namespace sp
