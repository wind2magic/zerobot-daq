/**
 * @file service.cpp
 * @brief ApiService 的认证、并发许可、路由分派与审计。
 *
 * 约束：
 *   - 认证先判 node_not_member：被移出集群的节点对写请求返回终态 503，不做引擎读。
 *   - Cookie 与 Bearer 分别解析；只有基础设施错误可以中断，一个凭据无效不掩盖另一个。
 *   - 并发许可在认证之后取得；登录许可推迟到正文读取与尺寸校验之后。
 *   - 审计只写不可逆短摘要与 ID，不写用户名原文、Cookie、CSRF 或令牌。
 */

#include "api/service.h"
#include "common/permissions.h"

#include <unistd.h>

#include <charconv>
#include <chrono>
#include <fstream>
#include <limits>
#include <sstream>
#include <system_error>

#include "common/crypto.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/textutil.h"
#include "engine/ai_worker_scope.h"

namespace sp {
namespace {

// 见文件后部定义：只有原支持 ?project_id= 的媒体读取路由才接受请求项目覆盖（§3.2）。
bool isMediaProjectRoute(const std::string &strRouteName);

}  // namespace

// ---- 主机 CPU（/proc/stat 聚合行） ----
//
// 只读取内核提供的累计计数器，进程内保存上一份样本；/metrics 抓取不碰 /proc。
// 内核对 iowait 的维护并不保证单调（已知可在某些配置/虚拟化下回退），因此任何
// 计数器回退都按"未知"处理，不能把负增量截断成 0。

bool parseHostCpuStat(const std::string &strStat, HostCpuCounters &out) {
    std::istringstream streamStat(strStat);
    std::string strLine;
    while (std::getline(streamStat, strLine)) {
        if (strLine.size() < 3U || strLine.compare(0, 3U, "cpu") != 0) continue;
        if (strLine.size() == 3U) return false;  // 聚合行缺少全部字段。
        const char cSeparator = strLine[3];
        if (cSeparator != ' ' && cSeparator != '\t') continue;  // cpu0 等分核行。
        std::istringstream streamFields(strLine.substr(3));
        HostCpuCounters countersParsed;
        for (size_t nIndex = 0; nIndex < countersParsed.m_arrCounters.size(); ++nIndex) {
            std::string strField;
            if (!(streamFields >> strField)) return false;
            uint64_t u64Value = 0;
            const char *szBegin = strField.data();
            const char *szEnd = szBegin + strField.size();
            const auto [szParsed, eError] = std::from_chars(szBegin, szEnd, u64Value, 10);
            // from_chars 对无符号拒绝负号与前缀；必须整段消费，避免 "12x" 被接受。
            if (eError != std::errc() || szParsed != szEnd) return false;
            countersParsed.m_arrCounters[nIndex] = u64Value;
        }
        out = countersParsed;
        return true;
    }
    return false;
}

double hostCpuBusyRatio(const HostCpuCounters &prev, const HostCpuCounters &cur) {
    constexpr double kUnknown = std::numeric_limits<double>::quiet_NaN();
    uint64_t u64TotalDelta = 0;
    uint64_t u64BusyDelta = 0;
    for (size_t nIndex = 0; nIndex < cur.m_arrCounters.size(); ++nIndex) {
        const uint64_t u64Prev = prev.m_arrCounters[nIndex];
        const uint64_t u64Cur = cur.m_arrCounters[nIndex];
        if (u64Cur < u64Prev) return kUnknown;  // 计数器回退（含 iowait）即不可信。
        const uint64_t u64Delta = u64Cur - u64Prev;
        if (u64TotalDelta > std::numeric_limits<uint64_t>::max() - u64Delta) return kUnknown;
        u64TotalDelta += u64Delta;
        // idle(3) 与 iowait(4) 计入总时间，但不计入 busy。
        if (nIndex != 3U && nIndex != 4U) {
            if (u64BusyDelta > std::numeric_limits<uint64_t>::max() - u64Delta) return kUnknown;
            u64BusyDelta += u64Delta;
        }
    }
    if (u64TotalDelta == 0) return kUnknown;
    return static_cast<double>(u64BusyDelta) / static_cast<double>(u64TotalDelta);
}

bool metricsSampleFresh(int64_t i64NowMs, int64_t i64SampleMs, int nRefreshSeconds) {
    if (i64SampleMs == 0) return false;  // 从未采样。
    // 与既有临时指标口径一致：时钟回拨导致样本"来自未来"时按 0 龄处理。
    const int64_t i64Age = i64NowMs > i64SampleMs ? i64NowMs - i64SampleMs : 0;
    return i64Age <= static_cast<int64_t>(nRefreshSeconds) * 3000;
}

Semaphore::Semaphore(int nLimit) : m_nLimit(nLimit) {}

// 尝试占用一个许可；已达上限返回 false。
bool Semaphore::tryAcquire() {
    std::lock_guard<std::mutex> lkCount(m_mtxCount);
    if (m_nInUse >= m_nLimit) {
        return false;
    }
    ++m_nInUse;
    return true;
}

// 归还一个许可；计数已为 0 时不动作，避免下溢。
void Semaphore::release() {
    std::lock_guard<std::mutex> lkCount(m_mtxCount);
    if (m_nInUse > 0) {
        --m_nInUse;
    }
}

// 返回当前占用数。
int Semaphore::inUse() const {
    std::lock_guard<std::mutex> lkCount(m_mtxCount);
    return m_nInUse;
}

ApiService::ApiService(const Config &pConfig)
    : m_config(pConfig),
      m_store(pConfig),
      m_semUploads(pConfig.m_nUploadConcurrency),
      m_semDownloads(pConfig.m_nDownloadConcurrency),
      m_semLogins(pConfig.m_nLoginConcurrency) {
    // 计数型指标在启动时置 0：否则首个事件发生前该指标不存在，Prometheus 里表现为
    // 指标缺失而非 0，告警表达式（如 increase(...) > 0）与仪表盘都会出现空洞。
    for (const char *szName : {"sp_write_rejected_capacity_total", "sp_db_unavailable_total",
                               "sp_blobs_unavailable_total", "sp_blobs_inconsistent_total",
                               "sp_blobs_reclaimed_total", "sp_blobs_reclaim_failed_total",
                               "sp_conversions_created_total", "sp_conversions_claimed_total",
                               "sp_conversions_succeeded_total", "sp_conversions_failed_total",
                               "sp_conversions_canceled_total",
                               "sp_conversions_lease_recovered_total",
                               "sp_uploads_created_total", "sp_packages_created_total",
                               "sp_versions_created_total", "sp_versions_published_total",
                               "sp_auth_legacy_token_requests_total",
                               "sp_tmp_bytes_collection_errors_total",
                               // 新版 QC（§12.2）：结论/覆盖/阻断/证据/流程计数器。
                               "sp_quality_report_pass_total",
                               "sp_quality_report_review_total",
                               "sp_quality_report_reject_total",
                               "sp_quality_report_qc_failed_total",
                               "sp_quality_coverage_insufficient_total",
                               "sp_quality_training_blocked_total",
                               "sp_quality_evidence_read_failed_total",
                               "sp_quality_evidence_invalid_total",
                               "sp_quality_candidates_invalid_total",
                               "sp_quality_recheck_total",
                               "sp_quality_submission_paused_total",
                               "sp_quality_late_result_total",
                               "sp_quality_freeze_failed_total"}) {
        Metrics::instance().increment(szName, 0);
    }

    // 唯一后端（distributed）：装配引擎网关；账号会话由引擎 web* 方法提供。
    m_upGateway = std::make_unique<EngineGateway>(m_config);
    m_upWebAuth = m_upGateway.get();
}

// 采集临时数据量与磁盘可用比例，采集失败时只计数不抛。
//
// - staging 样本缺失或过期时，临时字节数记为未知（m_optTemporaryBytes 为空）。
// - 采样时刻用单调时钟毫秒，供读取方判断样本新鲜度。
void ApiService::sampleTemporaryMetrics() {
    std::optional<uint64_t> optBytes;
    double dRatio = std::numeric_limits<double>::quiet_NaN();
    try {
        dRatio = m_store.freeRatio();
        const auto optStaging = m_upGateway->stagingBytes();
        const uint64_t u64HttpBytes = m_store.tmpBytes();
        if (!optStaging.has_value()) throw std::runtime_error("引擎 staging 样本未知或过期");
        optBytes = u64HttpBytes + *optStaging;
    } catch (const std::exception &errorScan) {
        logWarn("metrics.tmp_bytes_scan_failed", {{"error", errorScan.what()}});
        Metrics::instance().increment("sp_tmp_bytes_collection_errors_total");
    }
    {
        std::lock_guard<std::mutex> lkMetrics(m_mtxTemporaryMetrics);
        m_optTemporaryBytes = optBytes;
        m_dDiskAvailableRatio = dRatio;
        m_i64TemporarySampleMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    sampleHostCpuMetrics();
}

// 采样主机 CPU：读 /proc/stat 的聚合 cpu 行，与上一份样本求区间增量。
//
// - 首次采样只有累计值，没有区间，比例为未知（NaN）。
// - 读失败、坏值、计数器回退、零增量或溢出都写 NaN 并丢弃基准，绝不当成 0 busy。
// - 与临时指标共用 m_mtxTemporaryMetrics；抓取线程只读缓存，不做文件 I/O。
void ApiService::sampleHostCpuMetrics() {
    HostCpuCounters countersCurrent;
    bool bParsed = false;
    std::ifstream streamStat("/proc/stat");
    if (streamStat) {
        std::ostringstream bufferStat;
        bufferStat << streamStat.rdbuf();
        bParsed = parseHostCpuStat(bufferStat.str(), countersCurrent);
    }
    if (!bParsed) {
        logWarn("metrics.host_cpu_sample_failed", {});
    }
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> lkMetrics(m_mtxTemporaryMetrics);
    if (bParsed) {
        m_dHostCpuBusyRatio = m_optPreviousHostCpu.has_value()
                                  ? hostCpuBusyRatio(*m_optPreviousHostCpu, countersCurrent)
                                  : std::numeric_limits<double>::quiet_NaN();
        m_optPreviousHostCpu = countersCurrent;
    } else {
        m_dHostCpuBusyRatio = std::numeric_limits<double>::quiet_NaN();
        m_optPreviousHostCpu.reset();
    }
    m_i64HostCpuSampleMs = i64Now;
}

// 启动引擎网关；失败时写错误文案并返回 false。
bool ApiService::startEngine(std::string &strError) {
    if (!m_upGateway->start()) {
        strError = "分布式引擎启动失败";
        return false;
    }
    return true;
}

void ApiService::authenticate(RequestContext &ctxRequest) {
    // CV48: parse/size/whitelist and raw header cardinality precede every session read.
    const bool bQcHeartbeatRoute =
        ctxRequest.m_strRouteName == "POST /v1/quality/worker-heartbeat";
    if (bQcHeartbeatRoute) {
        validateQcWorkerHeartbeatBody(ctxRequest);
        const HttpRequest &req = ctxRequest.m_request;
        if (req.headerCount("authorization") != 1) {
            auditAuth(ctxRequest, "auth.unauthorized", "failure",
                      {{"reason", "heartbeat_authorization_count"}});
            throw err::unauthorized("QC Worker 心跳需要且只允许一个 Authorization: Bearer");
        }
        const std::string strAuth = req.headerOr("authorization", std::string());
        const std::string strPrefix = "Bearer ";
        if (strAuth.size() <= strPrefix.size() ||
            strAuth.compare(0, strPrefix.size(), strPrefix) != 0 ||
            strAuth.find(',') != std::string::npos) {
            auditAuth(ctxRequest, "auth.unauthorized", "failure",
                      {{"reason", "heartbeat_authorization_shape"}});
            throw err::unauthorized("QC Worker 心跳只接受唯一 Bearer 令牌");
        }
        if (req.headerCount("cookie") != 0) {
            auditAuth(ctxRequest, "auth.forbidden", "denied",
                      {{"reason", "heartbeat_cookie"}});
            throw err::unauthorized("QC Worker 心跳不接受 Cookie");
        }
        if (req.headerCount("x-project-id") != 0) {
            auditAuth(ctxRequest, "auth.forbidden", "denied",
                      {{"reason", "heartbeat_project_override"}});
            throw err::invalidRequest("QC Worker 心跳不接受项目覆盖");
        }
        if (req.headerCount("x-user-id") != 0) {
            auditAuth(ctxRequest, "auth.forbidden", "denied",
                      {{"reason", "heartbeat_user_override"}});
            throw err::invalidRequest("QC Worker 心跳不接受用户覆盖");
        }
        if (!req.m_strQuery.empty()) {
            auditAuth(ctxRequest, "auth.forbidden", "denied",
                      {{"reason", "heartbeat_query"}});
            throw err::invalidRequest("QC Worker 心跳不接受查询串");
        }
    }
    const AuthMode eMode = ctxRequest.m_pRoute != nullptr
                               ? ctxRequest.m_pRoute->m_eAuthMode
                               : AuthMode::kLegacyOrSession;
    const bool bRequireWrite = ctxRequest.m_pRoute != nullptr && ctxRequest.m_pRoute->m_bRequireWrite;
    // 被移除节点的写请求：必须给出终态 503 node_not_member（docs/api.md）。
    //
    // - 判定必须早于任何引擎读（webSession、新鲜度检查）：被移除的节点既非 Leader
    //   也无已知 Leader，那条读路径会先失败成可重试的 service_unavailable。
    // - 客户端会把 service_unavailable 当瞬时故障反复退避，与"终态、不得重试"相反。
    // - 读请求保持自然失败：liveness 与诊断仍然可用。
    if (bRequireWrite && !m_upGateway->isClusterVoter()) {
        auditAuth(ctxRequest, "auth.rejected", "failure", {{"reason", "node_not_member"}});
        throw sp::Error(503, "node_not_member", "本节点已被移出集群成员，不再接受写请求");
    }

    // 登录路由自行完成认证（此处不做任何令牌/会话解析）。
    if (eMode == AuthMode::kAuthLogin) {
        return;
    }

    // 会话 Cookie 同名出现两次一律 401（§3.4）。
    //
    // - 不选第一个或最后一个，也不回退 Bearer 绕过重复拒绝：否则攻击者可用重复
    //   Cookie 把"服务端认哪个"变成歧义（会话固定变体）。
    // - 日志只记事件，不记值。
    if (ctxRequest.m_request.cookieCount(m_config.m_strWebAuthCookieName) > 1) {
        auditAuth(ctxRequest, "auth.ambiguous", "failure", {{"reason", "duplicate_cookie"}});
        throw err::unauthorized("会话凭据重复");
    }

    // 分别解析 Cookie 与 Bearer（§3.2）。
    //
    // - "不是会话"或"凭据无效、过期"只是候选无效，另一个凭据可能仍然有效。
    // - 基础设施错误（503、无权 404 等）必须立即传播，不能被另一个凭据掩盖成 401。
    const auto optCookie = ctxRequest.m_request.cookieValue(m_config.m_strWebAuthCookieName);
    const std::string strAuthorization =
        ctxRequest.m_request.headerOr("authorization", std::string());
    std::string strBearer;
    if (!strAuthorization.empty()) {
        const std::string strPrefix = "Bearer ";
        if (strAuthorization.size() > strPrefix.size() &&
            strAuthorization.compare(0, strPrefix.size(), strPrefix) == 0) {
            strBearer = strAuthorization.substr(strPrefix.size());
        }
    }
    const bool bHasCookie = optCookie.has_value() && !optCookie->empty();
    const bool bHasBearer = !strBearer.empty();

    // 请求项目覆盖（§3.2）。
    //
    // - 接受方是 kLegacyOrSession 路由，以及 quality/、training/ 与 lineage/ 前缀的会话
    //   路由；覆盖只影响本次请求的授权视图，绝不修改会话当前项目。
    // - lineage 页面按本页项目发 X-Project-ID：引擎据此校验预期项目，未授权/不存在统一
    //   404，另一标签页切换项目不会改变本页读取的项目（只收窄到已授权视图，不扩权）。
    // - 显式 X-Project-ID 优先；?project_id= 仅对原本支持该参数的媒体 GET/HEAD 生效。
    // - 两者不同即 400，不静默择一。
    const bool bProjectScopedSession = eMode == AuthMode::kSession &&
        (ctxRequest.m_strRouteName.find("/v1/quality/") != std::string::npos ||
         ctxRequest.m_strRouteName.find("/v1/training/") != std::string::npos ||
         ctxRequest.m_strRouteName.find("/v1/lineage/") != std::string::npos);
    const std::string strHeaderProject =
        (eMode == AuthMode::kLegacyOrSession || bProjectScopedSession)
            ? ctxRequest.m_request.headerOr("x-project-id", std::string())
            : std::string();
    const bool bMediaRoute =
        eMode == AuthMode::kLegacyOrSession && isMediaProjectRoute(ctxRequest.m_strRouteName);
    const std::string strQueryProject =
        bMediaRoute ? ctxRequest.m_request.queryValue("project_id").value_or("") : std::string();
    if (!strQueryProject.empty() && !strHeaderProject.empty() &&
        strQueryProject != strHeaderProject) {
        throw err::invalidRequest("X-Project-ID 与 project_id 不一致");
    }

    // 单条凭据的解析结果：无效与过期都不终止解析。
    // 过期另记在请求上下文里，最终整理阶段附清除头（§3.4），不得覆盖 handler 的
    // 合法 Set-Cookie。
    struct CredentialResult {
        std::optional<WebSessionInfo> m_optSession;
        bool m_bExpired = false;
    };
    // CV45：受控功能开关路由先做 no-touch 鉴权，避免 exact 503（低 voter/learner、
    // 只读回放、malformed 激活）在 preflight 之前落一条 touch_web_session。
    //
    // 请求体在认证阶段尚未读取，无法只对显式 atomic_outbox:true 做无副作用 preparse；
    // 因此本路由整体 no-touch，普通功能开关也不再刷新 last_seen。CSRF、角色、凭据
    // 解析顺序与错误优先级完全不变；handler 仍在同一请求内完成原有 CAS/提交。
    const bool bNoTouch =
        ctxRequest.m_strRouteName == "POST /v1/admin/features/lineage" ||
        ctxRequest.m_strRouteName == "POST /v1/admin/lineage/report-blob-gate/enable" ||
        ctxRequest.m_strRouteName == "POST /v1/admin/lineage/report-blob-retire-gate/enable" ||
        bQcHeartbeatRoute;
    auto fnResolve = [this, &ctxRequest, bNoTouch](const std::string &strCredential,
                                                  const std::string &strProjectId,
                                                  bool bCookie) -> CredentialResult {
        CredentialResult result;
        try {
            result.m_optSession = m_upWebAuth->resolveSession(strCredential, strProjectId,
                                                              !bNoTouch);
            return result;
        } catch (Error &errorSession) {
            if (errorSession.m_strCode != "session_expired") {
                throw;  // 503/404 等是当前凭据的确定结果，不能被另一凭据掩盖。
            }
            result.m_bExpired = true;
            if (bCookie) {
                ctxRequest.m_bExpiredCookie = true;
            }
            Json jsFields;
            for (const auto &[strKey, strValue] : errorSession.m_vAudit) {
                jsFields[strKey] = strValue;
            }
            auditAuth(ctxRequest, "auth.session_expired", "failure", jsFields);
            return result;
        }
    };

    CredentialResult resCookie =
        bHasCookie ? fnResolve(*optCookie, strHeaderProject, true) : CredentialResult{};
    // 媒体请求项目（§3.2）：先确认是浏览器 Cookie 会话，再由引擎在覆盖项目视图上
    // 判定授权；无权与项目不存在同为 404，不泄露存在性。
    // 没有浏览器会话时不先触发 project_required，而是直接 404。
    if (!strQueryProject.empty()) {
        if (!resCookie.m_optSession.has_value() ||
            resCookie.m_optSession->m_strKind != "browser") {
            throw err::notFound("对象不存在");
        }
        resCookie = fnResolve(*optCookie, strQueryProject, true);
    }
    // Bearer 优先按用户会话解析；不是会话则回退旧项目 Token（仅切换窗口）。
    const CredentialResult resBearer =
        bHasBearer ? fnResolve(strBearer, std::string(), false) : CredentialResult{};

    // ---- 专用 AI Worker 会话：仅 Bearer、封闭路由、无项目/用户覆盖 ----
    //
    // 专用凭据在引擎 `webSession` 中先于普通会话解析；已识别键的任何失败已在
    // `fnResolve` 内以非 401 抛出，因此这里只处理成功解析后的范围收紧，绝不回落到
    // 普通会话或旧项目 Token。
    const auto fnIsDedicated = [](const std::optional<WebSessionInfo> &optSession) {
        return optSession.has_value() &&
               optSession->m_strKind == engine::ai::kAiWorkerDedicatedSessionKind;
    };
    const bool bCookieDedicated = fnIsDedicated(resCookie.m_optSession);
    const bool bBearerDedicated = fnIsDedicated(resBearer.m_optSession);
    if (bCookieDedicated || bBearerDedicated) {
        // 专用凭据必须且只能来自唯一 Bearer：Cookie、混合或未解析出的 Bearer 一律拒绝。
        if (bCookieDedicated || !bBearerDedicated || bHasCookie) {
            auditAuth(ctxRequest, "auth.forbidden", "denied",
                      {{"reason", "dedicated_bearer_only"}});
            throw err::forbidden("专用会话必须且只能使用 Bearer");
        }
        // 显式项目/用户覆盖不得作用于专用会话；它们不是普通项目会话的替代入口。
        const std::string strRawHeaderProject =
            ctxRequest.m_request.headerOr("x-project-id", std::string());
        const std::string strRawHeaderUser =
            ctxRequest.m_request.headerOr("x-user-id", std::string());
        if (!strRawHeaderProject.empty() || !strRawHeaderUser.empty()) {
            auditAuth(ctxRequest, "auth.forbidden", "denied",
                      {{"reason", "dedicated_override"}});
            throw err::forbidden("专用会话不接受项目或用户覆盖");
        }
        // 纯路由/头闸门：只放行 QC 队列、by-ID claim/begin-call/result 与带双头的精确 Blob。
        engine::ai::AiWorkerIngressRequest ingress;
        ingress.m_strMethod = ctxRequest.m_request.m_strMethod;
        ingress.m_strPath = ctxRequest.m_request.m_strPath;
        ingress.m_strQuery = ctxRequest.m_request.m_strQuery;
        ingress.m_strProjectId = resBearer.m_optSession->m_strProjectId;
        const std::string strTaskHeader =
            ctxRequest.m_request.headerOr("x-ai-task-id", std::string());
        const std::string strLeaseHeader =
            ctxRequest.m_request.headerOr("x-ai-lease-token", std::string());
        ingress.m_bHasTaskHeader = !strTaskHeader.empty();
        ingress.m_strTaskIdHeader = strTaskHeader;
        ingress.m_bHasLeaseHeader = !strLeaseHeader.empty();
        ingress.m_strLeaseTokenHeader = strLeaseHeader;
        const engine::ai::AiWorkerScopeDecision eDecision =
            engine::ai::classifyAiWorkerIngressSurface(ingress);
        if (!engine::ai::aiWorkerScopeAllowed(eDecision)) {
            auditAuth(ctxRequest, "auth.forbidden", "denied",
                      {{"reason", engine::ai::aiWorkerScopeDecisionCode(eDecision)}});
            throw err::forbidden("专用会话仅允许 AI 任务执行路由");
        }
    }

    // 两者都有效且用户或原会话项目不同即 401 auth_ambiguous（§3.2）。
    // 歧义检查必须在请求项目覆盖之前：覆盖只是当次授权视图，不能据此判定身份冲突。
    if (resCookie.m_optSession.has_value() && resBearer.m_optSession.has_value()) {
        std::optional<WebSessionInfo> optCookieBase = resCookie.m_optSession;
        if (!strHeaderProject.empty()) {
            CredentialResult resBase = fnResolve(*optCookie, std::string(), true);
            if (resBase.m_optSession.has_value()) {
                optCookieBase = resBase.m_optSession;
            }
        }
        if (optCookieBase->m_strUserId != resBearer.m_optSession->m_strUserId ||
            optCookieBase->m_strProjectId != resBearer.m_optSession->m_strProjectId) {
            Json jsFields;
            jsFields["user_id"] = optCookieBase->m_strUserId;
            jsFields["session"] = optCookieBase->m_strFingerprint;
            auditAuth(ctxRequest, "auth.ambiguous", "failure", jsFields);
            throw err::authAmbiguous("同时提供了身份不一致的 Cookie 与程序会话");
        }
    }

    // 有效 Cookie 优先；Cookie 无效（含过期）而程序会话有效时用 Bearer（§3.2）。
    std::optional<WebSessionInfo> optSession;
    bool bCookieSession = false;
    if (resCookie.m_optSession.has_value()) {
        optSession = resCookie.m_optSession;
        bCookieSession = true;
    } else if (resBearer.m_optSession.has_value()) {
        optSession = resBearer.m_optSession;
    }

    if (optSession.has_value()) {
        if (!bCookieSession && bProjectScopedSession && !strHeaderProject.empty() && optSession->m_strProjectId != strHeaderProject) throw err::notFound("对象不存在");
        if (!optSession.has_value()) throw err::unauthorized("登录已失效");
        const WebSessionInfo &infoSession = *optSession;
        if (bQcHeartbeatRoute && infoSession.m_strKind != "program") {
            auditAuth(ctxRequest, "auth.forbidden", "denied",
                      {{"reason", "heartbeat_not_program"}});
            throw err::forbidden("QC Worker 心跳只接受 program 会话");
        }
        if (bQcHeartbeatRoute && infoSession.m_strProjectId.empty()) {
            throw err::projectRequired("会话尚未选择项目");
        }
        const std::string strExpectedUser = ctxRequest.m_request.headerOr("x-user-id", std::string());
        if (!strExpectedUser.empty() && strExpectedUser != infoSession.m_strUserId) {
            auditAuth(ctxRequest, "auth.forbidden", "denied", {{"reason", "user_mismatch"}});
            throw err::forbidden("登录用户已改变，请重新提交任务");
        }
        ctxRequest.m_infoSession = infoSession;
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_bCookieSession = bCookieSession;
        ctxRequest.m_strSessionKind = infoSession.m_strKind;
        ctxRequest.m_strProjectId = infoSession.m_strProjectId;
        ctxRequest.m_bCanWrite = infoSession.m_bCanWrite;
        ctxRequest.m_strTokenFingerprint = infoSession.m_strFingerprint;
        // 业务接口要求当前项目（§4.7）：无项目返回 403 project_required。
        // 会话管理端点（session/project/logout）不要求当前项目。
        if (eMode == AuthMode::kLegacyOrSession && ctxRequest.m_strProjectId.empty()) {
            throw err::projectRequired("会话尚未选择项目");
        }
        if (bRequireWrite && !infoSession.m_bCanWrite) {
            // 只读会话发起写请求属于越权尝试，必须留痕（§8.5 认证类事件）。
            // 字段只放非敏感的原因码；用户、项目与会话摘要由 auditAuth 统一附加，
            // 此处不得写入令牌、Cookie 或请求正文。
            auditAuth(ctxRequest, "auth.forbidden", "denied", {{"reason", "read_only"}});
            throw err::forbidden("当前项目没有写权限");
        }
        if (bRequireWrite && eMode == AuthMode::kLegacyOrSession && !infoSession.m_bAdmin && !infoSession.m_jsPermissions.empty()) {
            std::string strPermission = "data.manage";
            const std::string &strRoute = ctxRequest.m_strRouteName;
            if (strRoute.find("/conversions") != std::string::npos) {
                // 转换请求体在认证阶段尚未由 HTTP 管线装载。普通转换与质检转换的
                // 具体权限由 Gateway 解析请求体后经 apply-time authorization 再核验。
                strPermission.clear();
            } else if (strRoute.find("/annotation") != std::string::npos) {
                strPermission = strRoute.find("/reviews") != std::string::npos ? "quality.review" : "annotation.edit";
                if (strRoute.find("/claim") != std::string::npos && hasProjectPermission(infoSession.m_jsPermissions, "quality.review")) strPermission = "quality.review";
                if (strRoute.find("/workflow") != std::string::npos) strPermission.clear();
            } else if (strRoute.find("/training") != std::string::npos) strPermission.clear();
            if (!strPermission.empty() && !hasProjectPermission(infoSession.m_jsPermissions, strPermission))
                throw err::forbidden("缺少操作所需的项目权限：" + strPermission);
        }
        // Cookie 会话的写请求校验 CSRF（程序会话豁免）。
        const bool bMutating = ctxRequest.m_request.m_strMethod != "GET" &&
                               ctxRequest.m_request.m_strMethod != "HEAD";
        if (bCookieSession && bMutating) {
            verifyCsrf(ctxRequest, infoSession);
            ctxRequest.m_bCsrfVerified = true;
        }
        // 管理端点权限初判（§5.9.3）：会话已解析但非管理员即 403。
        // 无会话的分支在下方统一 401（管理端点不接受旧项目令牌）；最终裁决在 apply 的
        // verifyAdminOperator。
        if (eMode == AuthMode::kAdminSession) {
            requireAdminSession(ctxRequest);
        }
        return;
    }

    // 两条凭据都没有解析出会话。
    //
    // - 过期的 Cookie 仍以 session_expired 作答，浏览器据此清理并回登录页，与"会话
    //   无效"区分。
    // - 会话与管理端点只接受用户会话；业务路由在 shadow 窗口才回退旧项目 Token。
    if (resCookie.m_bExpired) {
        throw err::sessionExpired("会话已过期，请重新登录");
    }
    if (eMode == AuthMode::kSession || eMode == AuthMode::kSessionCsrf ||
        eMode == AuthMode::kAdminSession) {
        // 这些端点只接受用户会话（管理端点明确不接受旧项目令牌）。
        throw err::unauthorized("需要用户会话");
    }
    if (!bHasBearer) {
        throw err::unauthorized("缺少会话凭据");
    }
    if (m_config.m_eLegacyTokenMode == LegacyTokenMode::kReject) {
        // §2 规则 4：只有确能在令牌表里认证通过的旧项目 Token 才返回
        // legacy_token_disabled 并计数。
        // - 无效或随机 Bearer 一律 401 unauthorized，不污染旧 Token 命中指标。
        // - 非鉴权失败（如无 Leader）原样抛出。
        try {
            m_upGateway->authenticate(ctxRequest, false);
        } catch (const sp::Error &errorAuth) {
            if (errorAuth.m_strCode != "unauthorized") {
                throw;
            }
            throw err::unauthorized("无效的会话凭据");
        }
        Metrics::instance().increment("sp_auth_legacy_token_requests_total");
        auditAuth(ctxRequest, "auth.legacy_token", "rejected", {{"mode", "reject"}});
        throw err::legacyTokenDisabled("旧项目 Token 已被禁用，请使用账号登录");
    }
    // shadow 窗口：旧 Token 仍可认证，但附 Deprecation/Sunset 头并计入命中指标。
    //
    // - 指标必须在认证成功之后递增：随机或无效 Bearer 不是旧 Token 命中。
    // - "认证成功但写权限不足"（authenticate 抛 403）也不算成功调用；在鉴权前累加
    //   会让任意乱码都污染该指标，使"归零再切 reject"的升级判据永远达不到。
    m_upGateway->authenticate(ctxRequest, bRequireWrite);
    Metrics::instance().increment("sp_auth_legacy_token_requests_total");
    auditAuth(ctxRequest, "auth.legacy_token", "shadow_accepted", {{"mode", "shadow"}});
    // 只置位、不在这里写头：业务处理报错会整体替换 Response，认证阶段的头会丢；
    // 由 finalizeResponse 在发送前统一附着（认证未成功不置位）。
    ctxRequest.m_bLegacyTokenShadow = true;
}

void ApiService::finalizeResponse(RequestContext &ctxRequest) {
    if (ctxRequest.m_bLegacyTokenShadow) {
        // shadow 窗口的弃用提示；setHeader 按名替换，与自动生成的 set-cookie 互不覆盖。
        ctxRequest.m_resResponse.setHeader("Deprecation", "true");
        ctxRequest.m_resResponse.setHeader("Sunset", m_config.m_strLegacySunset);
    }
    if (ctxRequest.m_bExpiredCookie) {
        // 过期 Cookie 的统一清除头（§3.4）：用配置的 Cookie 名（含可选 __Host- 前缀），
        // 属性与设置时一致。
        // 本次响应已有同名 Set-Cookie（重新登录等合法设置）时绝不覆盖，否则会把刚
        // 签发的新会话清掉。
        const std::string strCookie =
            ctxRequest.m_resResponse.headerOr("Set-Cookie", std::string());
        const std::string strPrefix = m_config.m_strWebAuthCookieName + "=";
        if (strCookie.size() < strPrefix.size() ||
            strCookie.compare(0, strPrefix.size(), strPrefix) != 0) {
            ctxRequest.m_resResponse.setHeader(
                "Set-Cookie", m_config.m_strWebAuthCookieName +
                                 "=; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=0");
        }
    }
}

void ApiService::verifyCsrf(const RequestContext &ctxRequest,
                            const WebSessionInfo &session) const {
    const std::string strHeader = ctxRequest.m_request.headerOr("x-csrf-token", std::string());
    if (strHeader.empty()) {
        auditAuth(ctxRequest, "auth.csrf_failed", "failure", {{"reason", "missing_header"}});
        throw err::csrfFailed("缺少 X-CSRF-Token");
    }
    // 常量时间比较（摘要比较，避免计时侧信道）。
    const std::string strProvidedDigest = tokenDigest(strHeader);
    if (!constantTimeEquals(strProvidedDigest, session.m_strCsrfDigest)) {
        auditAuth(ctxRequest, "auth.csrf_failed", "failure", {{"reason", "mismatch"}});
        throw err::csrfFailed("CSRF Token 校验失败");
    }
}

// 并发许可拒绝的回应必须带 Retry-After（设计文档 §5.1：429 客户端据此退避）。
//
// - 缺了它 SDK 只能退化为指数退避猜测，契约也不成立。
// - 这里用固定短退避：许可会在在途请求结束或连接释放时很快可用。
namespace {

// §3.2：只有原本支持 ?project_id= 的媒体读取路由才能用请求项目覆盖它。
//
// - 其他路由不泛化这条规则，否则任何 GET 都能借查询参数跨项目寻址。
// - 与路由表里的两个模板逐字对应，新增媒体路由时必须同批登记。
bool isMediaProjectRoute(const std::string &strRouteName) {
    return strRouteName ==
               "GET /v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/"
               "cameras/{camera}" ||
           strRouteName ==
               "HEAD /v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/"
               "cameras/{camera}";
}

// 构造并发上限错误，固定附加 Retry-After: 1。
sp::Error concurrencyLimited(const std::string &strMessage) {
    sp::Error errorLimit = err::concurrencyLimit(strMessage);
    errorLimit.m_optHeader = std::make_pair(std::string("Retry-After"), std::string("1"));
    return errorLimit;
}

}  // namespace

void ApiService::acquireLoginPermit(RequestContext &ctxRequest) {
    // 登录并发上限在正文完整读取且尺寸与结构验证之后才占用（§8.4）。
    //
    // - 若在读正文之前占用，慢速客户端只要发一个 Content-Length 却迟迟不送正文，
    //   就能占满默认 8 个登录许可，让所有人的登录都得到 429。
    // - 正文接收期由连接与 IP 限制、请求绝对超时约束，不需要再借许可。
    // - 超限仍是 429 concurrency_limit（带 Retry-After: 1）。
    if (!m_semLogins.tryAcquire()) {
        throw concurrencyLimited("登录并发已达上限，请稍后重试");
    }
    ctxRequest.m_nPermitKind = 3;
}

// 按路由名取得并发许可，并记下许可种类供 releasePermit 归还。
void ApiService::acquirePermit(RequestContext &ctxRequest) {
    const std::string &strName = ctxRequest.m_strRouteName;
    if (strName == "POST /v1/auth/login") {
        // 登录许可不经此处取得：见 acquireLoginPermit（由 handleAuthLogin 在正文
        // 解析之后、Argon2 验证之前调用）。
        return;
    }
    if (strName == "POST /v1/uploads" || strName == "PUT /v1/uploads/{id}/parts/{number}" ||
        strName == "POST /v1/uploads/{id}/complete") {
        if (!m_semUploads.tryAcquire()) {
            throw concurrencyLimited("上传并发已达上限，请稍后重试");
        }
        ctxRequest.m_nPermitKind = 1;
        return;
    }
    if (strName == "GET /v1/blobs/{id}" || strName == "HEAD /v1/blobs/{id}") {
        if (!m_semDownloads.tryAcquire()) {
            throw concurrencyLimited("下载并发已达上限，请稍后重试");
        }
        ctxRequest.m_nPermitKind = 2;
    }
}

// 归还本请求占用的许可；许可种类归零后重复调用不再释放。
void ApiService::releasePermit(RequestContext &ctxRequest) {
    if (ctxRequest.m_nPermitKind == 1) {
        m_semUploads.release();
        ctxRequest.m_nPermitKind = 0;
    } else if (ctxRequest.m_nPermitKind == 2) {
        m_semDownloads.release();
        ctxRequest.m_nPermitKind = 0;
    } else if (ctxRequest.m_nPermitKind == 3) {
        m_semLogins.release();
        ctxRequest.m_nPermitKind = 0;
    }
}

// 把请求分派给账号会话端点、引擎网关或本地处理器。
//
// - 账号会话端点由接入层自身处理（协议翻译，后端差异在 WebAuthBackend 内）。
// - 业务路由由网关翻译为 StorageEngine 调用；健康与指标端点由接入层处理。
void ApiService::handle(RequestContext &ctxRequest) {
    if (ctxRequest.m_pRoute == nullptr || !ctxRequest.m_pRoute->m_fnHandler) {
        throw err::internal("路由缺少处理器");
    }
    // 账号会话端点由接入层自身处理（协议翻译，后端差异在 WebAuthBackend 内）；
    // 业务路由（路由名含 "/v1/"）由网关翻译为 StorageEngine 调用；健康与指标端点同样由
    // 接入层处理。
    if (ctxRequest.m_strRouteName.starts_with("POST /v1/auth/") ||
        ctxRequest.m_strRouteName.starts_with("GET /v1/auth/")) {
        ctxRequest.m_pRoute->m_fnHandler(ctxRequest);
        return;
    }
    const bool bBusinessRoute = ctxRequest.m_strRouteName.find("/v1/") != std::string::npos;
    if (bBusinessRoute) {
        m_upGateway->handle(ctxRequest);
        return;
    }
    ctxRequest.m_pRoute->m_fnHandler(ctxRequest);
}

// 写认证类审计事件，字段只放不可逆短指纹（§8.5）。
//
// - 不复用 finish() 的项目上下文条件：登录、登出、限流、CSRF 失败恰好发生在项目
//   上下文之前或之外，而这些正是最需要留痕的事件。
// - 绝不写用户名原文、Cookie、CSRF、完整会话值或口令。
void ApiService::auditAuth(const RequestContext &ctxRequest, const std::string &strEvent,
                           const std::string &strResult, const Json &jsExtra) const {
    Json jsAudit = {{"event", strEvent},
                    {"result", strResult},
                    {"request_id", ctxRequest.m_strRequestId},
                    {"client_ip", ctxRequest.m_strClientIp.empty() ? ctxRequest.m_strClientAddress
                                                                   : ctxRequest.m_strClientIp}};
    if (ctxRequest.m_bWebSession) {
        jsAudit["user_id"] = ctxRequest.m_infoSession.m_strUserId;
        jsAudit["session"] = ctxRequest.m_infoSession.m_strFingerprint;
        jsAudit["session_kind"] = ctxRequest.m_strSessionKind;
    }
    if (!ctxRequest.m_strProjectId.empty()) {
        jsAudit["project_id"] = ctxRequest.m_strProjectId;
    }
    for (const auto &[strKey, jsValue] : jsExtra.items()) {
        jsAudit[strKey] = jsValue;
    }
    auditEventNamed(strEvent, jsAudit);
}

void ApiService::finish(const RequestContext &ctxRequest, double dSeconds, int nStatus) {
    // 每次请求结束刷新并发与队列指标，保证仪表盘不依赖采样时机。
    Metrics::instance().setGauge("sp_active_uploads", m_semUploads.inUse());
    Metrics::instance().setGauge("sp_active_downloads", m_semDownloads.inUse());
    // 文件任务队列：引擎不经进程内文件工作线程（上传与合并直接落 ChunkStore），
    // 队列恒为空；仍暴露该指标以保持告警表达式的输入存在（值为 0）。
    Metrics::instance().setGauge("sp_file_queue_length", 0);
    Metrics::instance().setGauge("sp_file_queue_capacity", m_config.m_nFileQueue);

    Json jsAudit = {{"request_id", ctxRequest.m_strRequestId},
                    {"operation", ctxRequest.m_strRouteName},
                    {"status", nStatus},
                    {"duration_ms", static_cast<int64_t>(dSeconds * 1000.0)},
                    {"client", ctxRequest.m_strClientIp.empty() ? ctxRequest.m_strClientAddress
                                                                : ctxRequest.m_strClientIp}};
    if (!ctxRequest.m_strProjectId.empty()) {
        jsAudit["project_id"] = ctxRequest.m_strProjectId;
        // 字段名必须是 token_fingerprint：键名 token 命中 log.cpp 的敏感键屏蔽表
        // （kForbiddenKeys），会被脱敏成 "[redacted]"，审计里就永远查不到指纹。
        // 值是已计算的不可逆短摘要，仍不得写明文令牌（§8.5）。
        jsAudit["token_fingerprint"] = ctxRequest.m_strTokenFingerprint;
    }
    // 账号会话：审计带用户 ID 与会话指纹（短摘要），不记录用户名（§4.7 避免高基数与
    // 个人信息），也不记录 Cookie、CSRF 或 Authorization 完整值。
    if (ctxRequest.m_bWebSession) {
        jsAudit["user_id"] = ctxRequest.m_infoSession.m_strUserId;
        jsAudit["session"] = ctxRequest.m_infoSession.m_strFingerprint;
        jsAudit["session_kind"] = ctxRequest.m_strSessionKind;
        if (ctxRequest.m_bCsrfVerified) {
            jsAudit["csrf"] = "ok";
        }
    }
    for (const auto &[strKey, strValue] : ctxRequest.m_mapPathParams) {
        jsAudit["path_" + strKey] = strValue;
    }
    if (!ctxRequest.m_strProjectId.empty() && nStatus < 500) {
        // 审计覆盖项目相关的全部请求；失败于认证之前的请求没有项目上下文。
        auditEvent(jsAudit);
    }
}

bool ApiService::checkReady(std::string &strDatabase, std::string &strStorage) {
    // 就绪 = 引擎判定（元数据多数派可用）且数据根目录可写。
    //
    // - 存储侧判据由 BlobStore 提供：API 层不直接做系统调用，也不拼数据目录路径。
    // - 顺序是先取引擎结果再结合存储结果；两个判定都需要求值，不能短路跳过存储检查。
    const bool bEngineReady = m_upGateway->ready(strDatabase);
    const bool bStorageReady = m_store.checkReady(strStorage);
    return bEngineReady && bStorageReady;
}

// 执行引擎周期维护；失败只告警，不中断后台线程。
void ApiService::runMaintenance() {
    try {
        m_upGateway->runMaintenance();
    } catch (const std::exception &errorException) {
        logWarn("maintenance.engine_failed", {{"error", errorException.what()}});
    }
}

// 刷新引擎运行时指标；失败只告警。
void ApiService::runMetricsRefresh() {
    try {
        m_upGateway->refreshRuntimeMetrics();
    } catch (const std::exception &errorException) {
        logWarn("metrics.refresh_failed", {{"error", errorException.what()}});
    }
}

// 按域执行引擎维护，异常由调用方处理。
void ApiService::runMaintenanceDomain(const std::string &strDomain) {
    m_upGateway->runMaintenanceDomain(strDomain);
}

}  // namespace sp
