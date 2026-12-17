/**
 * @file engine_gc.cpp
 * @brief 回收域实现：幂等记录、管理记录、审计、Web 会话、Blob 与已删版本。
 *
 * 约束：
 *   - 回收命令由 Leader 提交，删除裁决在 apply 内按当时的复制状态复核。
 *   - 判定只读复制状态，不读本机时钟、配置或文件存在性，同一条日志在各节点结果一致。
 *   - 无法判定一律保守保留：解析失败、缺字段、读失败都不当作"无引用"。
 *   - 管理记录与审计的回收各有运维闸门，默认关闭。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/timeutil.h"
#include "engine/chunkgctask.h"
#include "engine/annotationrec.h"
#include "engine/chunkretire.h"
#include "engine/chunkstore.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/lineage_report_ownership.h"
#include "engine/metastate.h"
#include "engine/placement.h"
#include "engine/webrecord.h"

// 版本墓碑/管理记录/Blob 回收、装配与跨节点 GC 实现。

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/timeutil.h"
#include "engine/chunkgctask.h"
#include "engine/annotationrec.h"
#include "engine/chunkretire.h"
#include "engine/chunkstore.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/placement.h"

namespace sp {
namespace engine {

// 版本墓碑 GC（§1 删除第二阶段：墓碑 → 数据回收 → PURGED）。
// 放在此处是因为它依赖 VersionStore、PackageStore 与 versionFromJson 等包记录辅助类型，
// 这些类型在上方匿名命名空间内定义。
int DistributedEngine::sweepIdempotency(int nLimit) {
    // 保留期（api.md 幂等约定）：幂等记录超过 IDEMPOTENCY_TTL_SECONDS 后由 Leader 经 Raft
    // 回收，避免客户端自选的键把状态机与复制日志永久撑大。
    // 记录存在期间重放仍返回原结果：过期只影响存储，不改幂等语义。
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return 0;
    }
    const int64_t i64Now = epochMsNow();
    const int64_t i64TtlMs = static_cast<int64_t>(m_config.m_nIdempotencyTtlSeconds) * 1000;
    // 扫描带起始键与条目上限（10 倍 nLimit），游标存内存（§5.2.3）。
    //
    // - 空前缀全量扫会让每轮维护读完整个 CF：幂等键由客户端自选，记录量可以很大。
    // - 续扫游标取上一轮最后扫到的键，作为排他起点。
    // - Leader 变更即自然重置；最坏结果是从头重扫，等同旧行为。
    const size_t nScanLimit = static_cast<size_t>(std::max(nLimit, 1)) * 10;
    std::string strAfterKey;
    {
        std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
        strAfterKey = m_strSweepIdempotencyAfterKey;
    }
    const auto scan = m_meta->scanGenericWithKeysFrom(MetaState::cfIdempotency(), "", strAfterKey,
                                                      nScanLimit);
    int nDeleted = 0;
    std::string strLastScanned;
    for (const auto &entry : scan.m_vEntries) {
        if (nDeleted >= nLimit) {
            break;  // 已达删除上限：游标停在最后扫到的条目，下一轮从这里续扫
        }
        strLastScanned = entry.m_strKey;
        Json jsRecord;
        try {
            jsRecord = parseJsonStrict(entry.m_strValue, "ResultRecord");
        } catch (const std::exception &) {
            continue;
        }
        const std::string strTenant = stringOrEmpty(jsRecord, "tenant");
        const std::string strKey = stringOrEmpty(jsRecord, "key");
        const int64_t i64CreatedAt = jsRecord.value("created_at_ms", int64_t{0});
        // - 缺 created_at_ms（升级前写入的记录）无法判定年龄，保守保留。
        if (strTenant.empty() || strKey.empty() || i64CreatedAt <= 0 ||
            i64Now - i64CreatedAt < i64TtlMs) {
            continue;
        }
        const auto optApplied =
            commit(cmd::encodeDeleteIdempotency(strTenant, strKey, i64CreatedAt));
        if (!optApplied.has_value()) {
            continue;
        }
        bool bDeleted = false;
        try {
            bDeleted = parseJsonStrict(*optApplied, "delete_idempotency").value("ok", false);
        } catch (const std::exception &) {
            bDeleted = false;
        }
        if (!bDeleted) {
            // - CAS 不匹配（记录被重写）等失败：跳过且不计入回收数，避免指标虚高。
            Json jsSkip;
            jsSkip["key"] = strKey;
            logWarn("engine.idempotency_gc_skipped", jsSkip);
            continue;
        }
        ++nDeleted;
        Metrics::instance().increment("sp_idempotency_swept_total");
    }
    // - 游标推进：本轮扫完整个 CF 且未触顶则回到头部，否则记下最后扫到的条目，下轮续扫。
    // - 删除数达上限时循环提前结束，同样保留游标，避免漏扫尾段。
    {
        const bool bExhausted = !scan.m_bTruncated && nDeleted < nLimit;
        std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
        m_strSweepIdempotencyAfterKey = bExhausted ? std::string() : strLastScanned;
    }
    return nDeleted;
}
// 管理记录保留期回收（§5.9.4）。
//
// - adminop/的安全回收判据：记录在 appendAdminOpWrites 写入 apply_index，即施加该命令的 Raft
// 日志索引。
// - 设快照的 lastIncludedIndex 为 S（RaftNode::snapshotIndex()，日志中 <= S的条目已被压缩），
// 安全余量为 M = kAdminOpReclaimSafetyMargin。
// - 只有 apply_index + M <= S 时才允许删除该去重记录。
//
// 该命令不可能再作为日志条目重放的理由：
// - Raft 的恢复与重放区间只有 (snapshotIndex, lastApplied]，快照已完整包含边界之前的状态，
// 日志里也不再有 <= S 的条目。
// - 复制循环对 nextIndex <= S 的落后节点直接改发 InstallSnapshot（raftnode.cpp 的
// m_bNeedSnapshot 分支），不补发条目，因此这些条目既不在本机日志里，也不会再下发。
// 于是 apply_index <= S - M 的条目在任何节点都不可能再进入 apply
//
// - 删除其去重记录不会改变任何仍可能被重放的条目的施加结果。
// - 时间不参与判定，本实现也不提供 adminop的时间配置项：按时间删不安全：
// 停机队列可能在任意时间之后重试同一 admin_op_id，此时若日志还没压缩越过它，
// 去重记录就是不重复执行的唯一屏障。
// - 时间窗口不提高安全性，只会少删；叠加在边界判据上（AND）虽然安全但没有收益，
// 只会多一个能关掉回收的配置。
//
// 边界判据只覆盖日志条目重放，另一种重放来自本节点离线管理队列（admin_queue/<seq>）：
// 它不在 Raft 日志里，不受日志压缩约束，提交成功但删除队列项前崩溃会重启后重提同一命令。
// - 决策侧：本节点队列非空时整轮跳过；队列条目没有可比对的时间序，逐条匹配更弱，
// 且队列通常在启动后很快清空。
// 别的节点保留旧队列项并重放时
//
// - 管理命令的 apply 是确定性的（不读时钟、不取随机数、不读本机状态），
// 重新施加得到同一业务状态（create 幂等、吊销幂等、撤销水位单调不减），admin_audit/<id>
// 同键覆盖。重放因此安全去重语义从"回放首结果"退化为"再施加一次"。
// - 未越过边界时记录再旧也保留；升级前写入的记录没有 apply_index，一律保留。
namespace {
// 运维闸门，默认关闭。
//
// - 两条回收命令的最低命令版本是 cv=3，旧二进制同样上报 cv=3，
// 提交侧门控分辨不出"支持cv=3"与"支持这两条 op"。
// - 滚动升级期间新 Leader 一旦提交回收命令，尚未升级的节点会因未知 op fail-stop。
// - 因此必须等所有节点升级完成后显式设 ADMIN_RETENTION_ENABLED=1；只认字面量 1，
// 其它值一律视为关闭。
// - 维护周期 300 s 读一次，成本可忽略；不放进 Config，便于同一二进制按集群分别启用。
bool adminRetentionEnabled() {
    const char *szValue = std::getenv("ADMIN_RETENTION_ENABLED");
    return szValue != nullptr && std::string(szValue) == "1";
}
}  // namespace
int DistributedEngine::reclaimAdminOpRecords(int nLimit) {
    // - 滚动升级闸门：默认关闭，见上方 adminRetentionEnabled() 的说明。
    if (!adminRetentionEnabled()) {
        return 0;
    }
    // - 边界只能来自 Raft 日志的权威状态：快照 lastIncludedIndex。
    if (m_raft == nullptr) {
        return 0;
    }
    return reclaimAdminOpRecordsAtBoundary(m_raft->snapshotIndex(), nLimit);
}

int DistributedEngine::reclaimAdminOpRecordsAtBoundary(uint64_t u64BoundaryIndex, int nLimit) {
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return 0;
    }
    Metrics &metrics = Metrics::instance();
    const uint64_t u64Margin = kAdminOpReclaimSafetyMargin;
    if (u64BoundaryIndex <= u64Margin) {
        // - 边界还不足一个安全余量：没有记录能被证明已被压缩越过。这是确定的 0，
        // 不是查询失败。
        metrics.setGauge("sp_adminop_reclaim_eligible", 0);
        return 0;
    }
    // - 引用检查（上文第二层）：本节点队列仍有待办条目时，无法证明这些 admin_op_id 不会被
    // 再次提交，本轮整体跳过。不发布 eligible 指标：这一轮没有完成判定。
    if (!m_raft->listAdminQueueEntries(1).empty()) {
        logWarn("engine.adminop_reclaim_queue_pending", {});
        return 0;
    }
    const size_t nScanLimit = std::max<size_t>(static_cast<size_t>(nLimit), 1) * 4;
    std::string strAfterKey;
    {
        std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
        strAfterKey = m_strSweepAdminOpAfterKey;
    }
    const MetaState::ScanPage page = m_meta->scanAdminOpRecordsFrom(strAfterKey, nScanLimit);
    if (page.m_bError) {
        // - 读不全就不判定：报 NaN 并计失败；报 0 会让读失败伪装成无积压。
        metrics.setGaugeDouble("sp_adminop_reclaim_eligible",
                               std::numeric_limits<double>::quiet_NaN());
        metrics.increment("sp_adminop_reclaim_failed_total");
        logWarn("engine.adminop_reclaim_scan_failed", {});
        return 0;
    }
    std::vector<std::string> vEligible;
    std::string strLastScanned;
    for (const MetaState::RawEntry &entry : page.m_vEntries) {
        if (vEligible.size() >= static_cast<size_t>(nLimit)) {
            break;  // 达到删除上限：游标停在最后**已判定**的键，下一轮从它的下一个续扫
        }
        strLastScanned = entry.m_strKey;
        Json jsRecord;
        try {
            jsRecord = parseJsonStrict(entry.m_strValue, "adminop");
        } catch (const std::exception &) {
            continue;
        }
        const uint64_t u64ApplyIndex = jsRecord.value("apply_index", uint64_t{0});
        if (u64ApplyIndex == 0 || u64ApplyIndex > u64BoundaryIndex - u64Margin) {
            continue;
        }
        const std::string strId = jsRecord.value("admin_op_id", std::string());
        if (strId.empty()) {
            continue;  // 旧记录没有 id 字段：无法构造精确删除键，保守保留
        }
        vEligible.push_back(strId);
    }
    metrics.setGauge("sp_adminop_reclaim_eligible",
                     static_cast<int64_t>(vEligible.size()));
    auto fnAdvanceCursor = [&](bool bExhausted) {
        // - 只在提交成功或本轮无删除后推进游标：提交失败保留游标，下一轮重试同一批。
        std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
        m_strSweepAdminOpAfterKey = bExhausted ? std::string() : strLastScanned;
    };
    if (vEligible.empty()) {
        fnAdvanceCursor(!page.m_bTruncated);
        return 0;
    }
    const auto optApplied = commit(cmd::encodeReclaimAdminOp(
        vEligible, u64BoundaryIndex, u64Margin, epochMsNow()));
    if (!optApplied.has_value()) {
        metrics.increment("sp_adminop_reclaim_failed_total");
        logWarn("engine.adminop_reclaim_commit_failed",
                {{"wanted", vEligible.size()}});
        return 0;
    }
    int64_t i64Deleted = 0;
    try {
        i64Deleted = parseJsonStrict(*optApplied, "reclaim_adminop").value("deleted", int64_t{0});
    } catch (const std::exception &) {
        i64Deleted = 0;
    }
    if (i64Deleted < 0) {
        i64Deleted = 0;
    }
    if (i64Deleted > 0) {
        metrics.increment("sp_adminop_reclaimed_total", i64Deleted);
    }
    fnAdvanceCursor(!page.m_bTruncated);
    return static_cast<int>(i64Deleted);
}

// admin_audit/ 的显式保留期回收。
//
// - 审计有留存价值，回收必须由 ADMIN_AUDIT_RETENTION_DAYS 显式打开；0 或不设即不回收，这是默认值。
// - 判据只有一条：审计记录里的 now_ms（命令携带的施加时刻）不晚于截断时刻。
// - 删除动作本身留痕：在同一 WriteBatch 写 admin_reclaim/admin_audit/<apply_index> （独立族，
// 见keycodec），内容为删除条数、被删 id的排序摘要、截断时刻与保留天数。
// - 回收不写 admin_audit/ 本身，因此不存在"回收产生待回收审计"的递归。
// - 审计键不被其它状态引用，"不得删除仍被引用"落实为：只按精确键删除，且记录里的admin_op_id
// 必须与要删的 id 一致；键值不匹配、时间不可解析、未过期的一律保留。
int DistributedEngine::pruneAdminAuditRecords(int nLimit) {
    // - 同上：审计保留期也要在所有节点升级完成后才能提交回收命令。
    if (!adminRetentionEnabled()) {
        return 0;
    }
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0) {
        return 0;
    }
    Metrics &metrics = Metrics::instance();
    const int nDays = m_config.m_nAdminAuditRetentionDays;
    metrics.setGauge("sp_admin_audit_retention_days", nDays);
    if (nDays <= 0) {
        // - 配置为不回收：这是确定的 0，不是查询失败，一条都不删。
        metrics.setGauge("sp_admin_audit_reclaim_eligible", 0);
        return 0;
    }
    if (!m_raft->isLeader()) {
        return 0;
    }
    const int64_t i64NowMs = epochMsNow();
    const int64_t i64CutoffMs =
        i64NowMs - static_cast<int64_t>(nDays) * 86400000LL;
    return pruneAdminAuditRecordsAtCutoff(i64CutoffMs, nLimit);
}

int DistributedEngine::pruneAdminAuditRecordsAtCutoff(int64_t i64CutoffMs, int nLimit) {
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return 0;
    }
    Metrics &metrics = Metrics::instance();
    const int nDays = m_config.m_nAdminAuditRetentionDays;
    if (nDays <= 0 || i64CutoffMs <= 0) {
        metrics.setGauge("sp_admin_audit_reclaim_eligible", 0);
        return 0;
    }
    const size_t nScanLimit = std::max<size_t>(static_cast<size_t>(nLimit), 1) * 4;
    std::string strAfterKey;
    {
        std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
        strAfterKey = m_strSweepAdminAuditAfterKey;
    }
    const MetaState::ScanPage page =
        m_meta->scanAdminAuditRecordsFrom(strAfterKey, nScanLimit);
    if (page.m_bError) {
        metrics.setGaugeDouble("sp_admin_audit_reclaim_eligible",
                               std::numeric_limits<double>::quiet_NaN());
        metrics.increment("sp_admin_audit_reclaim_failed_total");
        logWarn("engine.admin_audit_reclaim_scan_failed", {});
        return 0;
    }
    std::vector<std::string> vEligible;
    std::string strLastScanned;
    for (const MetaState::RawEntry &entry : page.m_vEntries) {
        if (vEligible.size() >= static_cast<size_t>(nLimit)) {
            break;  // 达到删除上限：同 adminop 侧，游标停在最后已判定的键
        }
        strLastScanned = entry.m_strKey;
        Json jsRecord;
        try {
            jsRecord = parseJsonStrict(entry.m_strValue, "admin_audit");
        } catch (const std::exception &) {
            continue;
        }
        const std::string strId = jsRecord.value("admin_op_id", std::string());
        if (strId.empty()) {
            continue;
        }
        const int64_t i64AuditMs = jsRecord.value("now_ms", int64_t{0});
        if (i64AuditMs <= 0 || i64AuditMs > i64CutoffMs) {
            continue;  // 未过期或时间不可判定：保留
        }
        vEligible.push_back(strId);
    }
    metrics.setGauge("sp_admin_audit_reclaim_eligible",
                     static_cast<int64_t>(vEligible.size()));
    auto fnAdvanceCursor = [&](bool bExhausted) {
        std::lock_guard<std::mutex> lkCursor(m_mtxSweepCursor);
        m_strSweepAdminAuditAfterKey = bExhausted ? std::string() : strLastScanned;
    };
    if (vEligible.empty()) {
        fnAdvanceCursor(!page.m_bTruncated);
        return 0;
    }
    const auto optApplied = commit(
        cmd::encodePruneAdminAudit(vEligible, i64CutoffMs, nDays, epochMsNow()));
    if (!optApplied.has_value()) {
        metrics.increment("sp_admin_audit_reclaim_failed_total");
        logWarn("engine.admin_audit_reclaim_commit_failed",
                {{"wanted", vEligible.size()}});
        return 0;
    }
    int64_t i64Deleted = 0;
    try {
        i64Deleted =
            parseJsonStrict(*optApplied, "prune_admin_audit").value("deleted", int64_t{0});
    } catch (const std::exception &) {
        i64Deleted = 0;
    }
    if (i64Deleted < 0) {
        i64Deleted = 0;
    }
    if (i64Deleted > 0) {
        metrics.increment("sp_admin_audit_reclaimed_total", i64Deleted);
    }
    fnAdvanceCursor(!page.m_bTruncated);
    return static_cast<int>(i64Deleted);
}

int DistributedEngine::sweepWebSessions(int nLimit) {
    // - §8：已撤销的会话立即回收；已过期（绝对或空闲超时）的会话超过宽限期后回收。
    // - 与会话解析同源判定（cfMeta 的 web-session/），避免解析已失效而状态机仍永久留存
    // 并进入快照。过期只影响存储：回收后旧 Cookie 由 401 session_expired 变为
    // 401 unauthorized（会话无效），对客户端都是重新登录。
    // - 浏览器与程序会话同一天然过期规则：先到者（min(绝对期限, 闲置期限)）生效，
    //   再等 WEB_SESSION_GC_GRACE_SECONDS 后回收。存量 absolute_expires_ms=0 的浏览器
    //   会话按 created_at + 配置租期补界；连创建时间都缺的记录 fail closed（按已过期回收）。
    // - 删除仍走 applyDeleteWebSession 的 last_seen CAS，扫描到提交之间被续用的会话不会
    //   被误删。
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return 0;
    }
    const int64_t i64Now = epochMsNow();
    const int64_t i64GraceMs = static_cast<int64_t>(m_config.m_nWebSessionGcGraceSeconds) * 1000;
    const size_t nPrefixLen = std::string(kPrefixWebSession).size();
    int nDeleted = 0;
    for (const auto &entry : m_meta->scanGenericWithKeys(MetaState::cfMeta(),
                                                        kPrefixWebSession)) {
        if (nDeleted >= nLimit) {
            break;
        }
        if (entry.m_strKey.size() <= nPrefixLen) {
            continue;
        }
        const std::string &strKey = entry.m_strKey;
        const auto optRecord = decodeWebSession(entry.m_strValue);
        if (!optRecord.has_value()) {
            continue;  // 形态不符：保守保留，不删看不懂的记录。
        }
        // - CAS 期望值取记录里的 last_seen（可能为 0：缺失时 apply 不做 CAS，只在确实
        //   无租约证据时回收）。
        const int64_t i64LastSeen = optRecord->i64LastSeenAtMs;
        if (!optRecord->m_bRevoked) {
            const int64_t i64Absolute = webSessionAbsoluteDeadlineMs(*optRecord);
            const int64_t i64Idle = webSessionIdleDeadlineMs(*optRecord);
            if (i64Absolute <= 0 || i64Idle <= 0) {
                // - 证据不足（缺绝对期限且缺创建时间，或缺闲置基准）：fail closed，
                //   视为已过期；dead_at 记为 0，宽限期后回收。绝不让 0 变成"永不过期"。
            } else {
                const int64_t i64DeadAt = std::min(i64Absolute, i64Idle);
                if (i64Now - i64DeadAt < i64GraceMs) {
                    continue;
                }
            }
        }
        const auto optApplied = commit(cmd::encodeDeleteWebSession(strKey, i64LastSeen));
        if (!optApplied.has_value()) {
            continue;  // 提交失败：下一轮再试。
        }
        bool bDeleted = false;
        try {
            bDeleted = parseJsonStrict(*optApplied, "delete_web_session").value("ok", false);
        } catch (const std::exception &) {
            bDeleted = false;
        }
        if (!bDeleted) {
            // - 扫描到提交之间会话被续用（CAS 不匹配）或状态异常：跳过且不计入回收数，
            // 否则指标会把"没删掉"报成"已回收"。
            Json jsSkip;
            jsSkip["key"] = strKey;
            logWarn("engine.web_session_gc_skipped", jsSkip);
            continue;
        }
        ++nDeleted;
        Metrics::instance().increment("sp_web_sessions_swept_total");
    }
    return nDeleted;
}


// Blob 回收流程（§4.1 / §4.2）。
//
// - 回收判据必须落在 apply 内：维护端在扫描候选与提交删除之间可能夹入新的引用（新草稿 Manifest），
// 按扫描快照删除会毁掉仍被引用的数据。
// - 判定只读复制状态（主记录扫描加显式来源上下文），不依赖可能尚未回填完成的二级索引。
// - 不读本机时钟、配置或文件存在性，同一条日志在所有节点得到相同结果。
bool DistributedEngine::safeBlobGcEnabled() {
    return m_meta != nullptr && m_meta->safeBlobGcEnabled();
}

bool DistributedEngine::enableSafeBlobGc(bool bEnabled) {
    if (m_meta == nullptr || m_raft == nullptr) {
        return false;
    }
    const auto optResult = commit(cmd::encodeEnableSafeBlobGc(bEnabled));
    if (!optResult.has_value()) {
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(*optResult, "enable_safe_blob_gc");
    } catch (const std::exception &) {
        return false;
    }
    return commitSucceeded(optResult) &&
           js.value("response", Json::object()).value("enabled", false) == bEnabled;
}

bool DistributedEngine::conversionCancelResolutionEnabled() {
    return m_meta != nullptr && m_meta->conversionCancelResolutionEnabled();
}

bool DistributedEngine::enableConversionCancelResolution(bool bEnabled) {
    if (m_meta == nullptr || m_raft == nullptr) {
        return false;
    }
    const auto optResult = commit(cmd::encodeEnableConversionCancelResolution(bEnabled));
    if (!optResult.has_value()) {
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(*optResult, "enable_conversion_cancel_resolution");
    } catch (const std::exception &) {
        return false;
    }
    return commitSucceeded(optResult) &&
           js.value("response", Json::object()).value("enabled", false) == bEnabled;
}

std::string DistributedEngine::applyEnableConversionCancelResolution(const Json &jsCmd) {
    // - 启用命令本身是 cv=3 op（§3.1 第 1/2 条）：提交侧门控保证全体成员明确支持 cv=3
    // 才可能提交成功，因此本 apply 成功即构成一致的复制边界（§3.1 第 4 条）。
    // - 命令只写标记，不改任务记录：边界之前的日志按旧语义重放，之后的走取消裁决。
    const bool bEnabled = jsCmd.value("enabled", false);
    if (!m_meta->setConversionCancelResolutionFlag(bEnabled)) {
        return applyStorageFailureResult("conversion_cancel_resolution 功能标记落盘失败");
    }
    return applyResult(true, "ok", "", Json{{"enabled", bEnabled}});
}

std::string DistributedEngine::applyEnableSafeBlobGc(const Json &jsCmd) {
    // - 启用命令本身是 cv=3 op（§3.1 第 1/2 条）：提交侧门控保证全体成员明确支持 cv=3
    // 才可能提交成功，因此本 apply 成功即构成一致的复制边界（§3.1 第 4 条）。
    const bool bEnabled = jsCmd.value("enabled", false);
    if (!m_meta->setSafeBlobGcFlag(bEnabled)) {
        return applyStorageFailureResult("safe_blob_gc 功能标记落盘失败");
    }
    return applyResult(true, "ok", "", Json{{"enabled", bEnabled}});
}

bool DistributedEngine::rebuildBlobProtectionIndex() {
    std::vector<MetaState::RawEntry> vEntries;
    if (!m_meta->scanGenericWithKeysChecked(MetaState::cfMeta(), std::string(kPrefixPackage),
                                            vEntries)) {
        m_mapBlobProtectionIndex.clear();
        m_bBlobProtectionIndexValid = false;
        return false;
    }
    std::map<std::string, std::vector<BlobReference>> mapIndex;
    for (const MetaState::RawEntry &entry : vEntries) {
        std::string strPackageId;
        uint64_t u64Version = 0;
        if (!decodePackageVersionKey(entry.m_strKey, strPackageId, u64Version)) {
            continue;
        }
        Json jsVersion;
        try {
            jsVersion = parseJsonStrict(entry.m_strValue, "VersionStore");
        } catch (const std::exception &) {
            m_mapBlobProtectionIndex.clear();
            m_bBlobProtectionIndexValid = false;
            return false;
        }
        const std::string strState = stringOrEmpty(jsVersion, "state");
        if (strState == "PURGED") {
            continue;
        }
        const bool bTombstone = strState == "DELETED";
        for (const std::string &strBlobId : manifestBlobIds(entry.m_strValue)) {
            mapIndex[strBlobId].push_back(
                BlobReference{strPackageId, u64Version, bTombstone});
        }
    }
    m_mapBlobProtectionIndex = std::move(mapIndex);
    m_bBlobProtectionIndexValid = true;
    return true;
}

bool DistributedEngine::scanBlobProtection(const std::string &strBlobId,
                                           const std::string &strSourcePackageId,
                                           uint64_t u64SourceVersion, BlobRefVerdict &verdict) {
    // - 一条 apply 首次建立索引，同一状态机代内后续 GC 命令点查引用集合，
    // 避免每个 Blob 都在 apply 临界区重复扫描全部 package/version 键。
    if (!m_bBlobProtectionIndexValid && !rebuildBlobProtectionIndex()) {
        verdict.m_bScanFailed = true;
        return false;
    }
    bool bSawLive = false;
    bool bSawTombstone = false;
    const auto iterRefs = m_mapBlobProtectionIndex.find(strBlobId);
    if (iterRefs == m_mapBlobProtectionIndex.end()) {
        return true;
    }
    for (const BlobReference &ref : iterRefs->second) {
        if (ref.m_strPackageId == strSourcePackageId && ref.m_u64Version == u64SourceVersion) {
            continue;  // 来源版本自身正在被回收，不保护自己的 Blob
        }
        if (ref.m_bTombstone) {
            bSawTombstone = true;  // 保留期保护：未进入 PURGED 的墓碑保守视为引用
        } else {
            bSawLive = true;  // DRAFT / PUBLISHED 及其它非墓碑有效状态
        }
    }
    verdict.m_bReferenced = bSawLive || bSawTombstone;
    verdict.m_bProtectedByTombstone = bSawTombstone && !bSawLive;
    return true;
}

namespace {

/** @brief 报告 stage/owner hold 的点查结论；读取失败不得退化成“没有保护”。 */
enum class ReportBlobHoldState {
    kAbsent,
    kHeld,
    kReadError,
};

/**
 * @brief 点查 `lineage/report-stage/<seg(blob)>` 与 `lineage/report-owner/<seg(blob)>`。
 *
 * 两族键都落在 meta CF，任一存在（值即使损坏或未知格式）就构成 typed 报告保留/归属。
 * 读取失败必须与“键不存在”区分：调用方按既有 storage failure 处理并重试，绝不据此
 * 删除字节。本函数只做存在性判定，不解释记录内容，也不提供通用扫描。
 */
ReportBlobHoldState readReportBlobHold(MetaState *pMeta, const std::string &strBlobId) {
    try {
        const bool bStage = pMeta->getGeneric(
            MetaState::cfMeta(), lineage_report_ownership::stageKey(strBlobId)).has_value();
        const bool bOwner = pMeta->getGeneric(
            MetaState::cfMeta(), lineage_report_ownership::ownerKey(strBlobId)).has_value();
        return (bStage || bOwner) ? ReportBlobHoldState::kHeld : ReportBlobHoldState::kAbsent;
    } catch (const std::exception &) {
        return ReportBlobHoldState::kReadError;
    }
}

}  // namespace

std::string DistributedEngine::applyBlobGcCommand(const Json &jsCmd, bool bPurge) {
    const std::string strObjectId = stringOrEmpty(jsCmd, "object_id");
    const std::string strSourcePackageId = stringOrEmpty(jsCmd, "source_package_id");
    const uint64_t u64SourceVersion = jsCmd.value("source_version", 0ULL);
    if (strObjectId.empty()) {
        // - 畸形命令（引擎自身编码的命令）：业务拒绝，不落盘、不删除。
        return applyResult(false, "invalid_command", "缺少 object_id", Json::object());
    }
    if (strSourcePackageId.empty() || u64SourceVersion == 0) {
        // - 没有有效来源上下文：无法证明"该 Blob 可回收"，保守跳过（§4.1）。绝不把
        // 缺来源当成"无引用"。
        return blobGcResult(kBlobGcSourceChanged, strObjectId, "missing_source_context");
    }
    // - ① 来源版本复核（同一 apply 边界内，不信任 Leader 的预读）。
    const auto optSource = m_meta->getPackageVersion(strSourcePackageId, u64SourceVersion);
    if (!optSource.has_value()) {
        return blobGcResult(kBlobGcSourceChanged, strObjectId, "source_version_missing");
    }
    Json jsSource;
    try {
        jsSource = parseJsonStrict(*optSource, "VersionStore");
    } catch (const std::exception &) {
        // - 来源记录解析失败：不得据此删除（解析失败 ≠ 无引用）。
        return applyResult(false, "scan_failed", "来源版本记录不可解析", Json::object());
    }
    if (stringOrEmpty(jsSource, "state") != "DELETED") {
        return blobGcResult(kBlobGcSourceChanged, strObjectId, "source_not_deleted");
    }
    // - ② 来源版本必须确实引用该 Blob：防止用无关版本当来源越权删除。
    bool bSourceRefers = false;
    for (const std::string &strBlob : manifestBlobIds(*optSource)) {
        if (strBlob == strObjectId) {
            bSourceRefers = true;
            break;
        }
    }
    if (!bSourceRefers) {
        return blobGcResult(kBlobGcSourceChanged, strObjectId,
                            "source_does_not_reference_blob");
    }
    // - ②b typed 报告保护：`lineage/report-stage/<seg(blob)>` 与
    //   `lineage/report-owner/<seg(blob)>` 是权威保留/归属。任一键存在（值即使损坏或未知
    //   格式）都不得进入本命令的任何破坏性写入；返回既有 still_referenced 保护结果，且
    //   protected_by 不为 tombstone，使普通包路径保留来源版本 DELETED 供重试，不把
    //   “被报告 hold 保护”伪装成“被已删除包墓碑保护”而推进 PURGED。
    //   真实本地读取错误按既有 storage failure 重试，不得静默当成没有保护。
    const ReportBlobHoldState eReportHold = readReportBlobHold(m_meta.get(), strObjectId);
    if (eReportHold == ReportBlobHoldState::kReadError) {
        return applyStorageFailureResult("血缘报告保护记录读取失败");
    }
    if (eReportHold == ReportBlobHoldState::kHeld) {
        return blobGcResult(kBlobGcStillReferenced, strObjectId,
                            "protected_by_report_owner", "live_version");
    }
    // - ③ 目标对象记录：回收（purge）要求它已是墓碑；删除要求它还不是墓碑。
    const auto optObject = m_meta->getObject(strObjectId);
    if (bPurge) {
        if (!optObject.has_value()) {
            return blobGcResult(kBlobGcAlreadyDeleted, strObjectId, "object_record_absent");
        }
        if (optObject->m_eState != ObjectState::kDeleted) {
            // - 删除尚未施加：绝不先移除对象记录（那会让记录消失而字节仍在，或反之）。
            return blobGcResult(kBlobGcSourceChanged, strObjectId, "object_not_tombstoned");
        }
    } else if (optObject.has_value() && optObject->m_eState == ObjectState::kDeleted) {
        return blobGcResult(kBlobGcAlreadyDeleted, strObjectId, "object_already_tombstoned");
    }
    // - ③b 归属复核：目标 Blob 必须属于来源版本所在项目。与 §4.2 的 Manifest 复核同一判据
    // （清单写入必须"属本项目"），因此合法的回收来源永远不会落在别的项目上；跨项目一律
    // 保守跳过，绝不用一个项目的墓碑版本去删另一个项目的字节。
    if (optObject.has_value()) {
        const std::string strSourceProject = packageProjectId(strSourcePackageId);
        if (!strSourceProject.empty() && optObject->m_strTenant != strSourceProject) {
            return blobGcResult(kBlobGcSourceChanged, strObjectId, "object_foreign_project");
        }
    }
    // - ④ 引用复核：按当前主记录重新扫描（覆盖扫描快照之后新写入的草稿版本）。
    BlobRefVerdict verdict;
    if (!scanBlobProtection(strObjectId, strSourcePackageId, u64SourceVersion, verdict) ||
        verdict.m_bScanFailed) {
        return applyResult(false, "scan_failed", "Blob 引用扫描失败，保守跳过回收", Json::object());
    }
    if (verdict.m_bReferenced) {
        // - 仍被引用是业务跳过，不是落盘失败；调用方据此不 releaseChunks、按保护者
        // 类型决定能否推进 PURGED（存活版本保护时保留本版本作为重试来源）。
        return blobGcResult(kBlobGcStillReferenced, strObjectId,
                            verdict.m_bProtectedByTombstone ? "protected_by_tombstone"
                                                            : "referenced_by_live_version",
                            verdict.m_bProtectedByTombstone ? "tombstone" : "live_version");
    }
    // - ⑤ 落盘：删除写对象墓碑；回收移除对象记录与其反向索引键（同批）。
    if (!bPurge) {
        const MetaState::DeleteOutcome eOutcome =
            m_meta->deleteObjectTombstone(strObjectId, jsCmd.value("commit_index", 0ULL));
        if (eOutcome == MetaState::DeleteOutcome::kStorageFailure) {
            return applyStorageFailureResult("对象墓碑落盘失败");
        }
        if (eOutcome == MetaState::DeleteOutcome::kAbsentOrDeleted) {
            return blobGcResult(kBlobGcAlreadyDeleted, strObjectId, "record_absent");
        }
        return blobGcResult(kBlobGcDeleted, strObjectId);
    }
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(), keyObject(strObjectId)));
    // - 对象回收即归属结束：残留的 blob-owner 会让该 blob_id 永久无法被再次使用。
    vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(),
                                           MetaState::keyBlobOwner(strObjectId)));
    if (optObject.has_value()) {
        const auto vDeletes = objectChunkRefIndexDeletes(*optObject);
        vWrites.insert(vWrites.end(), vDeletes.begin(), vDeletes.end());
    }
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("对象记录删除失败");
    }
    return blobGcResult(kBlobGcDeleted, strObjectId);
}

std::string DistributedEngine::packageProjectId(const std::string &strPackageId) {
    const auto optRaw = readPackageMetaStrict(*m_meta, strPackageId);
    if (!optRaw.has_value()) {
        return std::string();
    }
    return packageFromJson(*optRaw).m_strProjectId;
}

std::string DistributedEngine::validateManifestBlobs(const std::string &strProjectId,
                                                     const Json &jsManifest) {
    if (!jsManifest.is_object()) {
        return std::string();  // 无清单正文：由既有版本状态校验负责
    }
    const auto iterEntries = jsManifest.find("entries");
    if (iterEntries == jsManifest.end() || !iterEntries->is_array()) {
        return std::string();
    }
    for (const auto &jsEntry : *iterEntries) {
        const std::string strBlobId = stringOrEmpty(jsEntry, "blob_id");
        if (strBlobId.empty()) {
            return "清单条目缺少 blob_id";
        }
        const auto optObject = m_meta->getObject(strBlobId);
        if (!optObject.has_value()) {
            return "清单引用的 Blob 不存在";
        }
        if (!strProjectId.empty() && optObject->m_strTenant != strProjectId) {
            return "清单引用的 Blob 不属于本项目";
        }
        if (optObject->m_eState != ObjectState::kCommitted) {
            return "清单引用的 Blob 未处于 COMMITTED";
        }
    }
    return std::string();
}

int DistributedEngine::purgeDeletedVersions(int nLimit) {
    // - 本任务会提交 Raft 命令（delete_object_if_unreferenced /
    // purge_object_if_unreferenced / put_package_version），必须只在 Leader 上发起，
    // 门控条件与 sweepIdempotency 逐字一致。旧实现每个节点都跑，
    // 两节点先后提交针对同一对象的删除正好触发"apply 不幂等"路径：后到的一条确定性失败，
    // lastApplied 停住、propose/readIndex 全部失败，只能改代码恢复。
    if (m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()) {
        return 0;
    }
    // - 版本键：package/<pkg>/version/<ver>；listPackageMetaOnly 只返回包元数据记录
    // （键以 /meta 结尾），不再把版本记录当成"包"重复进内层；单包 V 个版本时总量
    // 从旧实现的 (1+V)·V ≈ O(V²) 降到 O(ΣV)。vTombstones 收集与保留期判定保持不变。
    // - 候选过滤（只作过滤，不是判据）：非墓碑版本引用的 Blob 连候选都不进
    // 真正的删除裁决在 delete/purge_object_if_unreferenced 的 apply 内按当时的主记录复核（§4.1）
    // 扫描与 apply 之间可能夹入新的草稿 Manifest 引用。
    //
    // - 解析失败一律 fail-closed：读不出记录内容就无法知道它引用了哪些 Blob，
    // 把它当"没有引用"会删掉活数据。本轮直接不做任何回收，下轮重试。
    std::vector<std::pair<std::string, std::string>> vTombstones;  // (package_id, version_json)
    std::set<std::string> setLiveBlobs;  // 仍被"非墓碑"版本引用的对象（候选过滤）
    std::vector<std::string> vPackageMetas;
    if (!m_meta->listPackageMetaOnlyChecked(vPackageMetas)) {
        logWarn("engine.purge_scan_package_failed", { {"node_id", m_config.m_strNodeId} });
        Metrics::instance().increment("sp_blob_gc_scan_failed_total");
        return 0;
    }
    for (const std::string &strPackageJson : vPackageMetas) {
        Json jsPackage;
        try {
            jsPackage = parseJsonStrict(strPackageJson, "PackageStore");
        } catch (const std::exception &) {
            logWarn("engine.purge_scan_package_unparsable", {{"node_id", m_config.m_strNodeId}});
            Metrics::instance().increment("sp_blob_gc_scan_failed_total");
            return 0;
        }
        const std::string strPackageId = stringOrEmpty(jsPackage, "package_id");
        // 无 package_id（项目记录或损坏记录）：跳过。新接口已排除版本记录，这里保留
        // 空 ID 过滤以兼容 package/ 前缀下可能残留的其它记录。
        if (strPackageId.empty()) {
            continue;
        }
        std::vector<std::string> vPackageVersions;
        if (!m_meta->listPackageVersionsChecked(strPackageId, vPackageVersions)) {
            logWarn("engine.purge_scan_versions_failed",
                    {{"node_id", m_config.m_strNodeId}, {"package_id", strPackageId}});
            Metrics::instance().increment("sp_blob_gc_scan_failed_total");
            return 0;
        }
        for (const std::string &strVersionJson : vPackageVersions) {
            Json jsVersion;
            try {
                jsVersion = parseJsonStrict(strVersionJson, "VersionStore");
            } catch (const std::exception &) {
                logWarn("engine.purge_scan_version_unparsable",
                        {{"node_id", m_config.m_strNodeId}, {"package_id", strPackageId}});
                Metrics::instance().increment("sp_blob_gc_scan_failed_total");
                return 0;
            }
            const std::string strState = stringOrEmpty(jsVersion, "state");
            if (strState == "DELETED" || strState == "PURGED") {
                vTombstones.emplace_back(strPackageId, strVersionJson);
            } else {
                for (const std::string &strBlobId : manifestBlobIds(strVersionJson)) {
                    setLiveBlobs.insert(strBlobId);
                }
            }
        }
    }
    // 测试缝（§4.3）：候选集合已取得、删除尚未提交；确定性交错点。
    if (m_fnPurgeAfterCandidatesForTest) {
        m_fnPurgeAfterCandidatesForTest();
    }
    int nPurged = 0;
    // 已确认可释放副本的块 id（只来自 apply 判定为 deleted/already_deleted 的候选
    // still_referenced / 失败一律不进，绝不按旧对象快照释放）。
    std::vector<std::string> vChunkIds;
    // 保留期：墓碑版本在 deleted_at 之后 VERSION_RETENTION_DAYS 天内不回收数据，
    // 否则"删除一个版本"会在下一轮维护（默认 300s）就变成物理消失，运维按配置
    // 期望的 7 天恢复窗口不存在。配置为 0 表示立即回收。
    const int64_t i64RetentionSeconds =
        m_config.m_nVersionRetentionSeconds > 0
            ? static_cast<int64_t>(m_config.m_nVersionRetentionSeconds)
            : 86400LL * std::max(0, m_config.m_nVersionRetentionDays);
    const int64_t i64RetentionMs = i64RetentionSeconds * 1000;
    const int64_t i64NowMs = epochMsNow();
    for (const auto &[strPackageId, strVersionJson] : vTombstones) {
        VersionStore version = versionFromJson(strVersionJson);
        // 已 PURGED 的版本回收已完成，不再是候选（旧实现在这里也计一次数，会让
        // nLimit 被历史墓碑吃掉）。
        if (version.m_strState != "DELETED") {
            continue;
        }
        if (version.m_strState == "DELETED") {
            // 保留期 fail-closed：deleted_at 缺失或解析失败时不得落到物理
            // 回收；那会让"删除一个版本"在下一轮维护（默认 300s）就不可逆地消失，
            // 绕过运维按配置期望的恢复窗口。跳过并告警，留给人去修正记录。
            if (i64RetentionMs > 0) {
                if (!version.m_strDeletedAt.has_value() || version.m_strDeletedAt->empty()) {
                    logWarn("engine.purge_deleted_at_missing",
                            {{"package_id", strPackageId}, {"version", version.m_u64Version}});
                    continue;
                }
                const auto optDeleted = parseRfc3339(*version.m_strDeletedAt);
                if (!optDeleted.has_value()) {
                    logWarn("engine.purge_deleted_at_unparsable",
                            {{"package_id", strPackageId},
                             {"version", version.m_u64Version},
                             {"deleted_at", *version.m_strDeletedAt}});
                    continue;
                }
                const int64_t i64DeletedMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        optDeleted->time_since_epoch())
                        .count();
                if (i64NowMs - i64DeletedMs < i64RetentionMs) {
                    continue;  // 仍在保留期内：跳过（不计数，留给下一轮）
                }
            }
            // 删除与回收以 apply 结果为准（§4.1）：本版本作为来源上下文，apply 内
            // 复核该版本仍是 DELETED 墓碑、且目标 Blob 不再被其它版本引用。
            bool bDisposalComplete = true;
            for (const std::string &strBlobId : manifestBlobIds(strVersionJson)) {
                if (setLiveBlobs.count(strBlobId) != 0) {
                    continue;  // 候选过滤：仍被存活版本引用，连提交都不必
                }
                const auto optDelete = commit(cmd::encodeDeleteObjectIfUnreferenced(
                    strBlobId, strPackageId, version.m_u64Version));
                if (!optDelete.has_value()) {
                    bDisposalComplete = false;  // 多数派不可用：保留 DELETED，下轮重试
                    break;
                }
                Json jsDelete;
                try {
                    jsDelete = parseJsonStrict(*optDelete, "delete_object_if_unreferenced");
                } catch (const std::exception &) {
                    bDisposalComplete = false;
                    break;
                }
                if (jsDelete.value("storage_failure", false)) {
                    bDisposalComplete = false;  // 落盘失败：绝不是"无引用"
                    break;
                }
                const Json jsDeleteResponse = jsDelete.value("response", Json::object());
                const std::string strOutcome = jsDeleteResponse.value("result", std::string());
                if (strOutcome == kBlobGcSourceChanged) {
                    // 来源已变（版本状态/清单不再匹配）：保留 DELETED 重试，不推进 PURGED。
                    bDisposalComplete = false;
                    break;
                }
                if (strOutcome == kBlobGcStillReferenced) {
                    // 仍被引用：不得依据旧对象快照调用 releaseChunks。
                    // * 保护者是其它未 PURGED 墓碑：那个版本自己会接手回收，本版本的
                    // 处置可视为完成（否则两个墓碑互保会永久循环）。
                    // * 保护者是存活版本：存活版本不是回收来源，本版本必须保留为后续
                    // 重试来源（不推进 PURGED）。
                    if (jsDeleteResponse.value("protected_by", std::string()) != "tombstone") {
                        bDisposalComplete = false;
                    }
                    continue;
                }
                if (strOutcome != kBlobGcDeleted && strOutcome != kBlobGcAlreadyDeleted) {
                    // 未知结果（含提交侧门控拒绝）：不得当成安全跳过。
                    bDisposalComplete = false;
                    break;
                }
                // 块列表取自删除前的对象记录（记录已进墓碑但仍保留引用列表）。
                const auto optObject = m_meta->getObject(strBlobId);
                if (optObject.has_value()) {
                    for (const ChunkRef &ref : optObject->m_vChunks) {
                        vChunkIds.push_back(ref.m_strChunkId);
                    }
                }
                const auto optPurge = commit(cmd::encodePurgeObjectIfUnreferenced(
                    strBlobId, strPackageId, version.m_u64Version));
                if (!optPurge.has_value()) {
                    bDisposalComplete = false;
                    break;
                }
                Json jsPurge;
                try {
                    jsPurge = parseJsonStrict(*optPurge, "purge_object_if_unreferenced");
                } catch (const std::exception &) {
                    bDisposalComplete = false;
                    break;
                }
                if (jsPurge.value("storage_failure", false)) {
                    bDisposalComplete = false;
                    break;
                }
                const std::string strPurgeOutcome =
                    jsPurge.value("response", Json::object()).value("result", std::string());
                if (strPurgeOutcome != kBlobGcDeleted &&
                    strPurgeOutcome != kBlobGcAlreadyDeleted &&
                    strPurgeOutcome != kBlobGcStillReferenced) {
                    bDisposalComplete = false;
                    break;
                }
                if (strPurgeOutcome == kBlobGcDeleted) {
                    Metrics::instance().increment("sp_objects_gc_total");
                }
            }
            if (!bDisposalComplete) {
                // 保留 DELETED：不推进 PURGED，保住后续重试来源（不得把未完成的删除
                // 当成安全跳过）。
                continue;
            }
            // PURGED 标记必须落盘成功才算完成：提交失败时版本仍是 DELETED，下一轮
            // 会以同一来源上下文重试（各步幂等），这里不计入回收数。
            version.m_strState = "PURGED";
            const std::string strJson = dumpJson(versionToJson(version, 0));
            if (!commitSucceeded(
                    commit(cmd::encodePutPackageVersion(strPackageId, version.m_u64Version,
                                                        strJson)))) {
                continue;  // 状态未推进：留给下一轮，不计入 nPurged
            }
        }
        ++nPurged;
        if (nLimit > 0 && nPurged >= nLimit) {
            break;
        }
    }
    (void)releaseChunks(vChunkIds);
    return nPurged;
}

}  // namespace engine
}  // namespace sp
