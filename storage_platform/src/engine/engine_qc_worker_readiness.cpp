/**
 * @file engine_qc_worker_readiness.cpp
 * @brief P4 QC Worker readiness engine slice (DRAFT / deliberately not compiled).
 *
 * STATUS
 * ------
 * This file is an unregistered scratch implementation. It is **not** in CMake. It
 * compiles against scratch header overlays in `/tmp/opencode/p4-overlay/include`; the
 * production build remains pending the shared-file integration below. It pins the runtime
 * shape against the frozen P4 contract in
 * `docs/ai-annotation-qc-p1-p2-implementation-status.md` and the CV48 reservation
 * (45 = outbox, 46 = projection, 47 = report, 48 = this readiness family).
 *
 * REQUIRED HEADER DECLARATIONS (queued; do not duplicate as new public interfaces)
 * ----------------------------------------------------------------------------
 * In `include/engine/distributed_engine.h`, add:
 *
 *   // public
 *   EngineResult qcWorkerReadinessGet(const std::string &strAdminUserId,
 *                                     const std::string &strAdminSessionDigest,
 *                                     const std::string &strProjectId);
 *   EngineResult qcWorkerReadinessPut(const std::string &strAdminUserId,
 *                                     const std::string &strAdminSessionDigest,
 *                                     const std::string &strProjectId,
 *                                     const Json &jsRequest,
 *                                     const std::string &strIdempotencyKey);
 *   EngineResult qcWorkerReadinessHeartbeat(const std::string &strSessionDigest,
 *                                           const Json &jsRequest);
 *
 *   // private
 *   Json qcWorkerReadinessAdvisory(const std::string &strProjectId);
 *   std::string applyQcWorkerReadinessEnrollment(const Json &jsCmd, uint64_t u64Index);
 *   std::string applyQcWorkerReadinessHeartbeat(const Json &jsCmd, uint64_t u64Index,
 *                                               uint64_t u64EntryTerm);
 *   QcWorkerHeartbeatFence m_qcWorkerHeartbeatFence;
 *
 * In `include/engine/command.h`, add one fixed command version and the two op literals:
 *
 *   inline constexpr uint64_t kQcWorkerReadinessCommandVersion = 48;
 *   inline constexpr char kQcWorkerReadinessSetV1[] = "set_qc_worker_readiness_v1";
 *   inline constexpr char kQcWorkerHeartbeatV1[]   = "qc_worker_heartbeat_v1";
 *
 * In `include/engine/raftnode.h`, add:
 *
 *   using ApplyFnWithTerm =
 *       std::function<std::string(uint64_t u64Index, uint64_t u64EntryTerm,
 *                                 const std::string &strCommand)>;
 *   void setApplyWithTerm(ApplyFnWithTerm fn);       // test/default ApplyFn unchanged
 *
 * and extend the existing `LineageAppendContext` with:
 *
 *   std::int64_t m_i64LeaderTermStartedMonotonicMs = 0;  // copied under lock
 *
 * Set that field in `becomeLeader()` from its existing `nowMs()` sample and copy it in
 * `lineageAppendContext()`. Do not derive the 90 s term-transition start from the first
 * heartbeat request and do not add a second lock-taking accessor.
 *
 * MERGE SEQUENCE (shared files; queued)
 * -------------------------------------
 * 1. command.h: CV48 + op literals + `minimumCommandVersionForOp` entries. When the full
 *    implementation is compiled, set the binary maximum to
 *    `kCurrentCommandVersion = kQcWorkerReadinessCommandVersion` (48). Do not wait for
 *    peer advertisement before building; the existing submission-side peer gating checks
 *    the running members before any CV48 append.
 * 2. raftnode.h/.cpp: record the leader-term-start monotonic value in `becomeLeader()`
 *    under `m_mtxRaft`, copy it into `LineageAppendContext`, and add the term-aware apply
 *    callback. `applyCommitted()` already has `optEntry->m_u64Term` under `m_mtxRaft`;
 *    capture it there and pass it to the callback after releasing the lock. Keep the
 *    existing `ApplyFn` constructors/tests intact. Install the private term-aware callback
 *    before starting the apply worker / any thread that can apply a command.
 * 3. distributed_engine.h: add only the declarations/member listed above.
 * 4. engine_apply.cpp: narrow overload
 *
 *      std::string applyCommand(uint64_t u64Index, const std::string &strCommand,
 *                               uint64_t u64EntryTerm);
 *
 *    The existing two-argument form forwards with `u64EntryTerm = 0`. `applyCommandBody`
 *    gains the same parameter and dispatches the two CV48 ops to the methods here. This
 *    keeps the existing version/fail-stop/ApplyVersionScope checks in the checked path.
 * 5. engine_adminqueue.cpp: the two CV48 ops must be appended with the CV44
 *    `RaftNode::AppendIdentity` (term/leader_epoch/conf_index frozen in the command) and
 *    must never take the Follower forward branch. The heartbeat is Leader-only.
 * 6. engine_workflow.cpp: replace the fixed `worker_readiness` stub with
 *    `jsOut["worker_readiness"] = qcWorkerReadinessAdvisory(strProjectId);`. Do not
 *    merge it with `worker_presence`.
 * 7. Gateway/API route wiring (handlers.cpp/gateway.cpp) stays a separate, later slice.
 *    The heartbeat route must not call the generic touching `webSession` path.
 *
 * READ PATH INVARIANT
 * -------------------
 * `qcWorkerReadinessAdvisory` captures the Raft append context, runs one current-term
 * `ensureFreshRead()`, takes exactly one RocksDB business-row `MetaStateReadSnapshot`, and
 * then rechecks the Raft term/leader epoch/committed config before returning known.
 * Activation/config, enrollment, heartbeats, session revocation, session expiry,
 * user/account and project grant are all read from that one snapshot. `snapshot.term()`
 * and `snapshot.commitIndex()` are restore metadata, not live Raft proof, and are never
 * used for the known/unknown decision.
 *
 * INGRESS ORDER
 * -------------
 * Heartbeat ingress is parse/size/field whitelist -> no-touch snapshot auth -> Leader
 * determination -> fresh enrollment/last-heartbeat read -> Leader-local rate/fence ->
 * append. Accepted and replayed heartbeats return 204 with no body. Rejections never
 * append and never touch `last_seen`.
 *
 * APPLY INVARIANT
 * ---------------
 * Heartbeat apply compares the command's frozen `leader_term` to the term of the
 * committed log entry (`u64EntryTerm`), not to the current role/term and not by taking
 * the Raft lock. The caller (RaftNode) captures the entry term under `m_mtxRaft` before
 * releasing it for the apply callback. Apply uses command-frozen absolute+idle expiry and
 * never reads local config or the wall clock. Snapshot/read corruption for admin, session,
 * user, grant, enrollment/heartbeat or idempotency returns the existing retryable
 * `applyStorageFailureResult`, never a deterministic 403 or skipped advancement.
 *
 * AUTHORIZATION BOUNDARY
 * ----------------------
 * Heartbeats accept exactly one program Bearer session, bound to its server-side project.
 * There is no project/user query override, no client time, and no client-supplied
 * generation/term. The ingress uses a no-touch snapshot read; it never calls
 * `webSession`/`webSessionExpired` on `m_meta` and never commits a touch before admission.
 *
 * SCRATCH COMPILE (not a production build)
 * ----------------------------------------
 * Header overlays: `/tmp/opencode/p4-overlay/include` (scratch copies of
 * `distributed_engine.h`, `raftnode.h` and `command.h` with only the declarations, field,
 * member and CV48 literals above).
 *
 *   g++ -std=c++20 -fsyntax-only \
 *     -I/tmp/opencode/p4-overlay/include -Iinclude -I. \
 *     -Ithird_party -Ithird_party/rocksdb/include \
 *     -Ithird_party/json/single_include -Ithird_party/grpc/include \
 *     src/engine/engine_qc_worker_readiness.cpp
 *
 * This checks every method body; it does not add the file to CMake or modify shared
 * sources. Gateway/term-hook scratch patches remain outside the production tree.
 */

#include "engine/distributed_engine.h"

#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/permissions.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/qc_worker_heartbeat_fence.h"
#include "engine/qc_worker_readiness.h"
#include "engine/qc_worker_readiness_store.h"
#include "engine/webrecord.h"
#include "engine/workflow.h"

namespace sp {
namespace engine {
namespace {

// The op literals and CV live in command.h at merge time. They are referenced as
// cmd::kQcWorkerReadinessSetV1 / cmd::kQcWorkerHeartbeatV1 /
// cmd::kQcWorkerReadinessCommandVersion so the draft does not carry local copies.

constexpr std::size_t kMaxEnrolledAccounts = kQcWorkerReadinessMaxEnrolledAccounts;
constexpr std::size_t kMaxCapabilityBytes = kQcWorkerReadinessStoreMaxCapabilityBytes;
constexpr std::size_t kMaxIdBytes = kQcWorkerReadinessMaxIdBytes;
constexpr std::int64_t kReportTtlMs = kQcWorkerReadinessReportTtlMs;

// ---------------------------------------------------------------------------
// Small JSON / clock helpers
// ---------------------------------------------------------------------------

bool exactKeys(const Json &js, std::initializer_list<const char *> vKeys) {
    if (!js.is_object() || js.size() != vKeys.size()) return false;
    for (const char *szKey : vKeys) {
        if (!js.contains(szKey)) return false;
    }
    return true;
}

bool readString(const Json &js, const char *szKey, std::string &strOut) {
    const auto iter = js.find(szKey);
    if (iter == js.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

bool readUint64(const Json &js, const char *szKey, std::uint64_t &u64Out) {
    const auto iter = js.find(szKey);
    if (iter == js.end() || !iter->is_number_unsigned()) return false;
    u64Out = iter->get<std::uint64_t>();
    return true;
}

bool readInt64(const Json &js, const char *szKey, std::int64_t &i64Out) {
    const auto iter = js.find(szKey);
    if (iter == js.end() || !iter->is_number_integer()) return false;
    i64Out = iter->get<std::int64_t>();
    return true;
}

bool readBool(const Json &js, const char *szKey, bool &bOut) {
    const auto iter = js.find(szKey);
    if (iter == js.end() || !iter->is_boolean()) return false;
    bOut = iter->get<bool>();
    return true;
}

bool readStringArray(const Json &js, const char *szKey, std::vector<std::string> &vOut) {
    const auto iter = js.find(szKey);
    if (iter == js.end() || !iter->is_array()) return false;
    vOut.clear();
    for (const Json &jsItem : *iter) {
        if (!jsItem.is_string()) return false;
        vOut.push_back(jsItem.get<std::string>());
    }
    return true;
}

bool validId(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kMaxIdBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue == 0x7F) return false;
    }
    return true;
}

bool isIdempotencyKeyShape(const std::string &strKey) {
    if (strKey.empty() || strKey.size() > 128) return false;
    for (unsigned char byValue : strKey) {
        if (byValue < 0x21 || byValue > 0x7E) return false;
    }
    return true;
}

std::int64_t steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::int64_t wallNowMs() { return epochMsNow(); }

EngineResult readinessError(int nStatus, const std::string &strCode,
                            const std::string &strMessage) {
    return {nStatus, {{"error", {{"code", strCode}, {"message", strMessage}}}}};
}

Json publicEnrollment(const QcWorkerReadinessStoredEnrollment &record) {
    Json jsOut = {{"project_id", record.m_strProjectId},
                  {"enabled", record.m_bEnabled},
                  {"generation", record.m_u64Generation},
                  {"account_ids", Json::array()}};
    for (const std::string &strAccountId : record.m_vAccountIds) {
        jsOut["account_ids"].push_back(strAccountId);
    }
    return jsOut;
}

Json readinessDecisionJson(const QcWorkerReadinessDecision &decision) {
    if (decision.m_bKnown) {
        return {{"known", true},
                {"compatible_workers",
                 decision.m_optCompatibleWorkers.has_value()
                     ? Json(*decision.m_optCompatibleWorkers)
                     : Json(nullptr)}};
    }
    return {{"known", false},
            {"reason", decision.m_strReason},
            {"compatible_workers", nullptr}};
}

// ---------------------------------------------------------------------------
// Snapshot config facts (one snapshot; no workflow::read(MetaState&))
// ---------------------------------------------------------------------------

struct ConfigFacts {
    bool m_bResolved = true;  // false -> worker_readiness_state_unresolved
    QcWorkerReadinessConfigState m_eState = QcWorkerReadinessConfigState::kDisabled;
    Json m_jsRequiredCapabilities = Json::object();
};

ConfigFacts readConfigFacts(const MetaStateReadSnapshot &snapshot,
                            const std::string &strProjectId) {
    ConfigFacts facts;
    std::string strActivationRaw;
    const MetaStateReadSnapshot::LookupStatus activationLookup =
        snapshot.get(MetaState::cfMeta(), workflow::activationKey(strProjectId),
                     strActivationRaw);
    if (activationLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        facts.m_bResolved = false;
        return facts;
    }
    if (activationLookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        facts.m_eState = QcWorkerReadinessConfigState::kDisabled;
        return facts;
    }

    Json jsActivation;
    try {
        jsActivation = parseJsonStrict(strActivationRaw, "qc activation");
    } catch (const std::exception &) {
        facts.m_eState = QcWorkerReadinessConfigState::kInvalid;
        return facts;
    }
    if (!jsActivation.is_object() || jsActivation.empty()) {
        facts.m_eState = QcWorkerReadinessConfigState::kDisabled;
        return facts;
    }
    const bool bEnabled = jsActivation.value("enabled", false);
    const std::uint64_t u64Revision = jsActivation.value("revision", std::uint64_t{0});
    const std::string strConfigId = stringOrEmpty(jsActivation, "config_id");
    const std::string strConfigDigest = stringOrEmpty(jsActivation, "config_digest");
    const bool bPaused = !bEnabled && u64Revision >= 1 && !strConfigId.empty();
    if (bPaused) {
        facts.m_eState = QcWorkerReadinessConfigState::kPaused;
        return facts;
    }
    if (!bEnabled) {
        facts.m_eState = QcWorkerReadinessConfigState::kDisabled;
        return facts;
    }
    if (strConfigId.empty() || strConfigDigest.empty()) {
        facts.m_eState = QcWorkerReadinessConfigState::kMismatch;
        return facts;
    }

    std::string strRecordRaw;
    const MetaStateReadSnapshot::LookupStatus recordLookup =
        snapshot.get(MetaState::cfMeta(),
                     workflow::projectConfigKey(strProjectId, strConfigId),
                     strRecordRaw);
    if (recordLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        facts.m_bResolved = false;
        return facts;
    }
    if (recordLookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        facts.m_eState = QcWorkerReadinessConfigState::kMismatch;
        return facts;
    }

    Json jsRecord;
    try {
        jsRecord = parseJsonStrict(strRecordRaw, "qc project config record");
    } catch (const std::exception &) {
        facts.m_eState = QcWorkerReadinessConfigState::kInvalid;
        return facts;
    }
    if (!jsRecord.is_object() ||
        jsRecord.value("config_digest", std::string()) != strConfigDigest) {
        facts.m_eState = QcWorkerReadinessConfigState::kMismatch;
        return facts;
    }
    const Json jsConfig = jsRecord.value("config", Json::object());
    if (!jsConfig.is_object()) {
        facts.m_eState = QcWorkerReadinessConfigState::kInvalid;
        return facts;
    }
    // Exact invalid-vs-mismatch split is not frozen by the contract. Keep the
    // conservative split documented here: malformed body = invalid; identity or
    // policy-shape disagreement = mismatch.
    if (workflow::validateProjectConfig(jsConfig).has_value()) {
        facts.m_eState = QcWorkerReadinessConfigState::kInvalid;
        return facts;
    }
    const std::string strRules = jsConfig.value("rules_version", std::string());
    const std::string strExtractor = jsConfig.value("extractor_version", std::string());
    if (jsConfig.value("mode", std::string()) !=
            workflow::kQualityModeAnnotatedMultimodalV1 ||
        jsConfig.value("report_schema_version", std::string()) != "2" ||
        strRules.empty() || strExtractor.empty()) {
        facts.m_eState = QcWorkerReadinessConfigState::kMismatch;
        return facts;
    }
    std::string strContract = "0";
    if (jsConfig.contains("config_contract_version")) {
        const Json &jsContract = jsConfig["config_contract_version"];
        if (!jsContract.is_string() || jsContract.get<std::string>().empty()) {
            facts.m_eState = QcWorkerReadinessConfigState::kMismatch;
            return facts;
        }
        strContract = jsContract.get<std::string>();
    }
    facts.m_eState = QcWorkerReadinessConfigState::kActive;
    facts.m_jsRequiredCapabilities = {
        {"converter", "lerobot-event-qc"},
        {"modes", Json::array({workflow::kQualityModeAnnotatedMultimodalV1})},
        {"report_schema_versions", Json::array({"2"})},
        {"qc_rule_versions", Json::array({strRules})},
        {"extractor_versions", Json::array({strExtractor})},
        {"config_contract_versions", Json::array({strContract})}};
    return facts;
}

// ---------------------------------------------------------------------------
// Snapshot auth/revocation/idle facts
// ---------------------------------------------------------------------------

// Pure deadline/revocation predicates. They mirror the existing
// DistributedEngine::webSessionAbsoluteDeadlineMs / webSessionIdleDeadlineMs /
// webSessionExpired / sessionCredentialRevoked rules, but take only the record + water /
// config so they work against a MetaStateReadSnapshot and in replicated apply. At merge,
// make the existing members delegate here (or move these to a shared pure header) instead
// of keeping two copies of the predicate.
enum class RevocationState { kValid, kRevoked, kStorageError };

std::int64_t sessionAbsoluteDeadline(const WebSessionRecord &record,
                                     const Config &config) {
    if (record.i64AbsoluteExpiresMs > 0) return record.i64AbsoluteExpiresMs;
    if (record.i64CreatedAtMs <= 0) return 0;
    const std::int64_t i64Seconds =
        record.m_strKind == "program"
            ? static_cast<std::int64_t>(config.m_nWebProgramSessionSeconds)
            : static_cast<std::int64_t>(config.m_nWebSessionAbsoluteSeconds);
    return record.i64CreatedAtMs + i64Seconds * 1000;
}

std::int64_t sessionIdleDeadline(const WebSessionRecord &record,
                                 const Config &config) {
    const std::int64_t i64Base =
        record.i64LastSeenAtMs > 0 ? record.i64LastSeenAtMs : record.i64CreatedAtMs;
    if (i64Base <= 0) return 0;
    return i64Base + static_cast<std::int64_t>(config.m_nWebSessionIdleSeconds) * 1000;
}

bool sessionExpired(const WebSessionRecord &record, const Config &config,
                    std::int64_t i64NowWallMs) {
    if (i64NowWallMs <= 0) return true;  // no time evidence: fail closed
    const std::int64_t i64Absolute = sessionAbsoluteDeadline(record, config);
    if (i64Absolute <= 0 || i64NowWallMs >= i64Absolute) return true;
    const std::int64_t i64Idle = sessionIdleDeadline(record, config);
    if (i64Idle <= 0 || i64NowWallMs > i64Idle) return true;
    return false;
}

bool sessionRevokedByWater(const WebSessionRecord &record, std::int64_t i64RevokedAtMs,
                           std::uint64_t u64RevokedThroughIndex, bool bOrderEnabled) {
    if (i64RevokedAtMs == 0 && u64RevokedThroughIndex == 0) return false;
    if (!bOrderEnabled) {
        return i64RevokedAtMs > 0 && record.i64CreatedAtMs <= i64RevokedAtMs;
    }
    if (record.m_u64CreatedIndex == 0) return true;
    return u64RevokedThroughIndex > 0 &&
           record.m_u64CreatedIndex <= u64RevokedThroughIndex;
}

RevocationState sessionRevocation(const MetaStateReadSnapshot &snapshot,
                                  const WebSessionRecord &record) {
    if (record.m_bRevoked) return RevocationState::kRevoked;

    bool bOrderEnabled = false;
    std::string strFeatureRaw;
    const MetaStateReadSnapshot::LookupStatus featureLookup =
        snapshot.get(MetaState::cfMeta(), keyCredentialOrderFeature(), strFeatureRaw);
    if (featureLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        return RevocationState::kStorageError;
    }
    if (featureLookup == MetaStateReadSnapshot::LookupStatus::kOk) {
        try {
            const Json jsFeature =
                parseJsonStrict(strFeatureRaw, "feature/credential_order_v1");
            if (!jsFeature.is_object() || !jsFeature.contains("enabled") ||
                !jsFeature["enabled"].is_boolean()) {
                return RevocationState::kStorageError;
            }
            bOrderEnabled = jsFeature["enabled"].get<bool>();
        } catch (const std::exception &) {
            return RevocationState::kStorageError;
        }
    }

    std::int64_t i64RevokedAtMs = 0;
    std::uint64_t u64RevokedThroughIndex = 0;
    std::string strWaterRaw;
    const MetaStateReadSnapshot::LookupStatus waterLookup =
        snapshot.get(MetaState::cfMeta(),
                     keyUserSessionRevokeWater(record.m_strUserId), strWaterRaw);
    if (waterLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        return RevocationState::kStorageError;
    }
    if (waterLookup == MetaStateReadSnapshot::LookupStatus::kOk) {
        try {
            const Json jsWater =
                parseJsonStrict(strWaterRaw, "user-session-revoke-water");
            if (!jsWater.is_object()) return RevocationState::kStorageError;
            i64RevokedAtMs = jsWater.value("revoked_at_ms", std::int64_t{0});
            u64RevokedThroughIndex =
                jsWater.value("revoked_through_index", std::uint64_t{0});
        } catch (const std::exception &) {
            return RevocationState::kStorageError;
        }
    }
    return sessionRevokedByWater(record, i64RevokedAtMs, u64RevokedThroughIndex,
                                 bOrderEnabled)
               ? RevocationState::kRevoked
               : RevocationState::kValid;
}

enum class AuthReadStatus { kValid, kRevoked, kNotGranted, kUnknown, kStorageError };

struct AuthFacts {
    AuthReadStatus m_eStatus = AuthReadStatus::kUnknown;
    bool m_bExpiryResolved = false;
    std::int64_t m_i64CredentialExpiresWallMs = 0;
    std::int64_t m_i64CredentialIdleExpiresWallMs = 0;
    bool m_bAdmin = false;
    bool m_bHasSession = false;
    WebSessionRecord m_sSession;
};

/**
 * @brief Shared snapshot auth rules for ingress, admin checks and apply.
 *
 * Only the expiry source differs afterwards: ingress computes absolute/idle from the
 * live config and freezes them; apply uses the command-frozen deadlines and never reads
 * local config or the wall clock. All session/revocation/user/grant rules live here.
 */
void readAuthCommon(const MetaStateReadSnapshot &snapshot,
                    const std::string &strProjectId, const std::string &strAccountId,
                    const std::string &strSessionDigest, bool bRequireProgram,
                    bool bRequireProjectBound, bool bRequireNonAdmin,
                    bool bRequireGrant, AuthFacts &facts) {
    std::string strSessionRaw;
    const MetaStateReadSnapshot::LookupStatus sessionLookup =
        snapshot.get(MetaState::cfMeta(), keyWebSession(strSessionDigest), strSessionRaw);
    if (sessionLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        facts.m_eStatus = AuthReadStatus::kStorageError;
        return;
    }
    if (sessionLookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        facts.m_eStatus = AuthReadStatus::kRevoked;
        return;
    }
    const auto optSession = decodeWebSession(strSessionRaw);
    if (!optSession.has_value()) {
        facts.m_eStatus = AuthReadStatus::kStorageError;
        return;
    }
    if (bRequireProgram && optSession->m_strKind != "program") {
        facts.m_eStatus = AuthReadStatus::kNotGranted;
        return;
    }
    if (!bRequireProgram && optSession->m_strKind != "browser" &&
        optSession->m_strKind != "program") {
        facts.m_eStatus = AuthReadStatus::kNotGranted;
        return;
    }
    if (bRequireProjectBound &&
        (optSession->m_strProjectId.empty() ||
         optSession->m_strProjectId != strProjectId)) {
        facts.m_eStatus = AuthReadStatus::kNotGranted;
        return;
    }
    if (optSession->m_strUserId != strAccountId) {
        facts.m_eStatus = AuthReadStatus::kRevoked;
        return;
    }
    const RevocationState revocation = sessionRevocation(snapshot, *optSession);
    if (revocation == RevocationState::kStorageError) {
        facts.m_eStatus = AuthReadStatus::kStorageError;
        return;
    }
    if (revocation == RevocationState::kRevoked) {
        facts.m_eStatus = AuthReadStatus::kRevoked;
        return;
    }
    facts.m_sSession = *optSession;
    facts.m_bHasSession = true;

    std::string strUserRaw;
    const MetaStateReadSnapshot::LookupStatus userLookup =
        snapshot.get(MetaState::cfMeta(), keyUser(strAccountId), strUserRaw);
    if (userLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        facts.m_eStatus = AuthReadStatus::kStorageError;
        return;
    }
    if (userLookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        facts.m_eStatus = AuthReadStatus::kRevoked;
        return;
    }
    const auto optUser = decodeWebUser(strUserRaw);
    if (!optUser.has_value()) {
        facts.m_eStatus = AuthReadStatus::kStorageError;
        return;
    }
    if (optUser->m_bDisabled) {
        facts.m_eStatus = AuthReadStatus::kRevoked;
        return;
    }
    facts.m_bAdmin = optUser->m_bAdmin;
    if (bRequireNonAdmin && optUser->m_bAdmin) {
        facts.m_eStatus = AuthReadStatus::kNotGranted;
        return;
    }
    if (!bRequireGrant) {
        facts.m_eStatus = AuthReadStatus::kValid;
        return;
    }

    std::string strGrantRaw;
    const MetaStateReadSnapshot::LookupStatus grantLookup =
        snapshot.get(MetaState::cfMeta(),
                     keyUserProject(strAccountId, strProjectId), strGrantRaw);
    if (grantLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        facts.m_eStatus = AuthReadStatus::kStorageError;
        return;
    }
    if (grantLookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        facts.m_eStatus = AuthReadStatus::kNotGranted;
        return;
    }
    const auto optGrant = decodeUserProject(strGrantRaw);
    if (!optGrant.has_value()) {
        facts.m_eStatus = AuthReadStatus::kStorageError;
        return;
    }
    if (!hasProjectPermission(projectPermissions(optGrant->m_jsPermissions,
                                                 optGrant->m_bCanWrite),
                              "data.convert")) {
        facts.m_eStatus = AuthReadStatus::kNotGranted;
        return;
    }
    facts.m_eStatus = AuthReadStatus::kValid;
}

/** @brief Ingress auth: live config computes absolute+idle and freezes both. */
AuthFacts readIngressAuthFacts(const MetaStateReadSnapshot &snapshot,
                               const Config &config, const std::string &strProjectId,
                               const std::string &strAccountId,
                               const std::string &strSessionDigest,
                               std::int64_t i64NowWallMs) {
    AuthFacts facts;
    readAuthCommon(snapshot, strProjectId, strAccountId, strSessionDigest,
                   /*bRequireProgram=*/true, /*bRequireProjectBound=*/true,
                   /*bRequireNonAdmin=*/true, /*bRequireGrant=*/true, facts);
    if (facts.m_eStatus != AuthReadStatus::kValid) return facts;
    const std::int64_t i64Absolute =
        sessionAbsoluteDeadline(facts.m_sSession, config);
    const std::int64_t i64Idle = sessionIdleDeadline(facts.m_sSession, config);
    if (i64Absolute <= 0 || i64Idle <= 0) {
        facts.m_eStatus = AuthReadStatus::kUnknown;
        return facts;
    }
    if (i64NowWallMs <= 0 || sessionExpired(facts.m_sSession, config, i64NowWallMs)) {
        facts.m_eStatus = AuthReadStatus::kRevoked;
        return facts;
    }
    facts.m_bExpiryResolved = true;
    facts.m_i64CredentialExpiresWallMs = i64Absolute;
    facts.m_i64CredentialIdleExpiresWallMs = i64Idle;
    return facts;
}

/**
 * @brief Apply auth: no local config or wall clock.
 *
 * Uses the command-frozen absolute+idle deadlines and rechecks an explicit absolute
 * expiry from the stored session record when that record carries one.
 */
AuthFacts readApplyAuthFacts(const MetaStateReadSnapshot &snapshot,
                             const std::string &strProjectId,
                             const std::string &strAccountId,
                             const std::string &strSessionDigest,
                             std::int64_t i64NowWallMs,
                             std::int64_t i64FrozenExpiresWallMs,
                             std::int64_t i64FrozenIdleExpiresWallMs) {
    AuthFacts facts;
    readAuthCommon(snapshot, strProjectId, strAccountId, strSessionDigest,
                   /*bRequireProgram=*/true, /*bRequireProjectBound=*/true,
                   /*bRequireNonAdmin=*/true, /*bRequireGrant=*/true, facts);
    if (facts.m_eStatus != AuthReadStatus::kValid) return facts;
    if (i64NowWallMs <= 0 || i64FrozenExpiresWallMs <= i64NowWallMs ||
        i64FrozenIdleExpiresWallMs <= i64NowWallMs) {
        facts.m_eStatus = AuthReadStatus::kRevoked;
        return facts;
    }
    if (facts.m_sSession.i64AbsoluteExpiresMs > 0 &&
        facts.m_sSession.i64AbsoluteExpiresMs != i64FrozenExpiresWallMs) {
        facts.m_eStatus = AuthReadStatus::kUnknown;
        return facts;
    }
    facts.m_bExpiryResolved = true;
    facts.m_i64CredentialExpiresWallMs = i64FrozenExpiresWallMs;
    facts.m_i64CredentialIdleExpiresWallMs = i64FrozenIdleExpiresWallMs;
    return facts;
}

enum class AdminCheck { kAllowed, kDenied, kStorageError };

AdminCheck adminAllowedFromSnapshot(const MetaStateReadSnapshot &snapshot,
                                    const Config &config,
                                    const std::string &strUserId,
                                    const std::string &strSessionDigest,
                                    std::int64_t i64NowWallMs,
                                    std::string &strCode) {
    if (strUserId.empty() || strSessionDigest.empty() || i64NowWallMs <= 0) {
        strCode = "unauthorized";
        return AdminCheck::kDenied;
    }
    AuthFacts facts;
    readAuthCommon(snapshot, /*strProjectId=*/std::string(), strUserId,
                   strSessionDigest, /*bRequireProgram=*/false,
                   /*bRequireProjectBound=*/false, /*bRequireNonAdmin=*/false,
                   /*bRequireGrant=*/false, facts);
    if (facts.m_eStatus == AuthReadStatus::kStorageError ||
        facts.m_eStatus == AuthReadStatus::kUnknown) {
        strCode = "state_unresolved";
        return AdminCheck::kStorageError;
    }
    if (facts.m_eStatus != AuthReadStatus::kValid || !facts.m_bAdmin) {
        strCode = facts.m_bHasSession ? "forbidden" : "unauthorized";
        return AdminCheck::kDenied;
    }
    const std::int64_t i64Absolute =
        sessionAbsoluteDeadline(facts.m_sSession, config);
    const std::int64_t i64Idle = sessionIdleDeadline(facts.m_sSession, config);
    if (i64Absolute <= 0 || i64Idle <= 0) {
        strCode = "state_unresolved";
        return AdminCheck::kStorageError;
    }
    if (i64NowWallMs >= i64Absolute || i64NowWallMs > i64Idle) {
        strCode = "unauthorized";
        return AdminCheck::kDenied;
    }
    return AdminCheck::kAllowed;
}

AdminCheck readApplyAdminCheck(const MetaStateReadSnapshot &snapshot,
                               const std::string &strUserId,
                               const std::string &strSessionDigest,
                               std::int64_t i64NowWallMs,
                               std::string &strCode) {
    if (strUserId.empty() || strSessionDigest.empty() || i64NowWallMs <= 0) {
        strCode = "unauthorized";
        return AdminCheck::kDenied;
    }
    AuthFacts facts;
    readAuthCommon(snapshot, /*strProjectId=*/std::string(), strUserId,
                   strSessionDigest, /*bRequireProgram=*/false,
                   /*bRequireProjectBound=*/false, /*bRequireNonAdmin=*/false,
                   /*bRequireGrant=*/false, facts);
    if (facts.m_eStatus == AuthReadStatus::kStorageError ||
        facts.m_eStatus == AuthReadStatus::kUnknown) {
        strCode = "state_unresolved";
        return AdminCheck::kStorageError;
    }
    if (facts.m_eStatus != AuthReadStatus::kValid || !facts.m_bAdmin) {
        strCode = "forbidden";
        return AdminCheck::kDenied;
    }
    // Apply only rechecks the record's explicit absolute expiry with the command clock;
    // idle stays an ingress/read-path rule, matching the existing admin apply contract.
    if (facts.m_sSession.i64AbsoluteExpiresMs > 0 &&
        facts.m_sSession.i64AbsoluteExpiresMs <= i64NowWallMs) {
        strCode = "session_expired";
        return AdminCheck::kDenied;
    }
    return AdminCheck::kAllowed;
}

enum class AccountEligibility { kOk, kInvalid, kStorageError };

AccountEligibility accountEligibleForEnrollment(
    const MetaStateReadSnapshot &snapshot, const std::string &strProjectId,
    const std::string &strAccountId) {
    std::string strUserRaw;
    const MetaStateReadSnapshot::LookupStatus userLookup =
        snapshot.get(MetaState::cfMeta(), keyUser(strAccountId), strUserRaw);
    if (userLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        return AccountEligibility::kStorageError;
    }
    if (userLookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return AccountEligibility::kInvalid;
    }
    const auto optUser = decodeWebUser(strUserRaw);
    if (!optUser.has_value()) return AccountEligibility::kStorageError;
    if (optUser->m_bDisabled || optUser->m_bAdmin) return AccountEligibility::kInvalid;

    std::string strGrantRaw;
    const MetaStateReadSnapshot::LookupStatus grantLookup =
        snapshot.get(MetaState::cfMeta(),
                     keyUserProject(strAccountId, strProjectId), strGrantRaw);
    if (grantLookup == MetaStateReadSnapshot::LookupStatus::kError) {
        return AccountEligibility::kStorageError;
    }
    if (grantLookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return AccountEligibility::kInvalid;
    }
    const auto optGrant = decodeUserProject(strGrantRaw);
    if (!optGrant.has_value()) return AccountEligibility::kStorageError;
    if (!hasProjectPermission(projectPermissions(optGrant->m_jsPermissions,
                                                 optGrant->m_bCanWrite),
                              "data.convert")) {
        return AccountEligibility::kInvalid;
    }
    return AccountEligibility::kOk;
}

enum class IdemApplyRead { kAbsent, kReplay, kConflict, kInvalid, kStorageError };

/** @brief Apply idempotency read that distinguishes absence from corrupt/read failure. */
IdemApplyRead readIdempotencyForApply(const MetaStateReadSnapshot &snapshot,
                                      const Json &jsCmd, Json &jsReplay,
                                      std::string &strMessage) {
    const std::string strTenant = stringOrEmpty(jsCmd, "idempotency_tenant");
    const std::string strKey = stringOrEmpty(jsCmd, "idempotency_key");
    const std::string strFingerprint =
        stringOrEmpty(jsCmd, "idempotency_fingerprint");
    if (strTenant.empty() || strKey.empty() || strFingerprint.empty()) {
        strMessage = "缺少幂等上下文";
        return IdemApplyRead::kInvalid;
    }
    std::string strRaw;
    const MetaStateReadSnapshot::LookupStatus lookup =
        snapshot.get(MetaState::cfIdempotency(),
                     keyIdempotency(strTenant, strKey), strRaw);
    if (lookup == MetaStateReadSnapshot::LookupStatus::kError) {
        strMessage = "幂等记录读取失败";
        return IdemApplyRead::kStorageError;
    }
    if (lookup == MetaStateReadSnapshot::LookupStatus::kAbsent) {
        return IdemApplyRead::kAbsent;
    }
    Json jsRecord;
    try {
        jsRecord = parseJsonStrict(strRaw, "idempotency record");
    } catch (const std::exception &) {
        strMessage = "既有幂等记录不可解析";
        return IdemApplyRead::kStorageError;
    }
    if (!jsRecord.is_object() || !jsRecord.contains("fingerprint") ||
        !jsRecord["fingerprint"].is_string()) {
        strMessage = "既有幂等记录不可解析";
        return IdemApplyRead::kStorageError;
    }
    if (jsRecord["fingerprint"].get<std::string>() != strFingerprint) {
        strMessage = "同幂等键的请求内容不同";
        return IdemApplyRead::kConflict;
    }
    jsReplay = jsRecord.value("response", Json::object());
    return IdemApplyRead::kReplay;
}

EngineResult translateReadinessCommit(const std::optional<std::string> &optResult) {
    if (!optResult.has_value()) {
        return readinessError(503, "database_unavailable", "提交失败，请重试");
    }
    Json jsResult;
    try {
        jsResult = parseJsonStrict(*optResult, "qc worker readiness result");
    } catch (const std::exception &) {
        return readinessError(503, "database_unavailable", "提交结果不可解析");
    }
    if (jsResult.value("ok", false)) {
        return {200, jsResult.value("response", Json::object())};
    }
    const std::string strCode = stringOrEmpty(jsResult, "code");
    const std::string strMessage = stringOrEmpty(jsResult, "message");
    int nStatus = 503;
    if (strCode == "invalid_request") nStatus = 400;
    else if (strCode == "forbidden" || strCode == "unauthorized") nStatus = 403;
    else if (strCode == "conflict" || strCode == "not_leader" ||
             strCode == "generation_mismatch" || strCode == "disabled" ||
             strCode == "not_enrolled") nStatus = 409;
    return readinessError(nStatus, strCode.empty() ? "database_unavailable" : strCode,
                          strMessage.empty() ? "命令未成功" : strMessage);
}

// ---------------------------------------------------------------------------
// Command readers
// ---------------------------------------------------------------------------

bool readEnrollmentCommand(const Json &jsCmd,
                           QcWorkerReadinessEnrollmentUpdateRequest &request,
                           std::string &strError) {
    if (!exactKeys(jsCmd,
                   {"op", "cv", "project_id", "expected_generation", "new_generation",
                    "enabled", "account_ids", "leader_term", "leader_epoch",
                    "conf_index", "source", "operator_user_id", "session_digest",
                    "now_ms", "idempotency_tenant", "idempotency_key",
                    "idempotency_fingerprint"})) {
        strError = "登记命令字段不在白名单内";
        return false;
    }
    if (!readString(jsCmd, "project_id", request.m_strProjectId) ||
        !readUint64(jsCmd, "expected_generation", request.m_u64ExpectedGeneration) ||
        !readUint64(jsCmd, "new_generation", request.m_u64NewGeneration) ||
        !readBool(jsCmd, "enabled", request.m_bEnabled) ||
        !readStringArray(jsCmd, "account_ids", request.m_vAccountIds)) {
        strError = "登记命令字段缺失或类型错误";
        return false;
    }
    std::uint64_t u64LeaderTerm = 0;
    std::uint64_t u64LeaderEpoch = 0;
    std::uint64_t u64ConfIndex = 0;
    if (!readUint64(jsCmd, "leader_term", u64LeaderTerm) ||
        !readUint64(jsCmd, "leader_epoch", u64LeaderEpoch) ||
        !readUint64(jsCmd, "conf_index", u64ConfIndex)) {
        strError = "登记命令缺少追加身份";
        return false;
    }
    (void)u64LeaderTerm;
    (void)u64LeaderEpoch;
    (void)u64ConfIndex;  // append identity is enforced at append; apply uses generation CAS
    if (request.m_u64NewGeneration != request.m_u64ExpectedGeneration + 1) {
        strError = "新代次必须等于 expected_generation + 1";
        return false;
    }
    if (!request.m_bEnabled && !request.m_vAccountIds.empty()) {
        strError = "disabled 登记必须使用空账户列表";
        return false;
    }
    if (request.m_vAccountIds.size() > kMaxEnrolledAccounts) {
        strError = "登记账户超过上限";
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < request.m_vAccountIds.size(); ++nIndex) {
        if (!validId(request.m_vAccountIds[nIndex])) {
            strError = "登记账户 ID 非法";
            return false;
        }
        for (std::size_t nPrevious = 0; nPrevious < nIndex; ++nPrevious) {
            if (request.m_vAccountIds[nPrevious] == request.m_vAccountIds[nIndex]) {
                strError = "登记账户重复";
                return false;
            }
        }
    }
    return true;
}

bool readHeartbeatCommand(const Json &jsCmd,
                          QcWorkerReadinessHeartbeatWriteRequest &request,
                          std::int64_t &i64NowMonotonicMs,
                          std::string &strError) {
    if (!exactKeys(jsCmd,
                   {"op", "cv", "project_id", "account_id", "enrollment_generation",
                    "leader_term", "leader_epoch", "conf_index",
                    "observed_monotonic_ms", "now_monotonic_ms", "now_wall_ms",
                    "credential_expires_wall_ms", "credential_idle_expires_wall_ms",
                    "session_digest", "capabilities"})) {
        strError = "心跳命令字段不在白名单内";
        return false;
    }
    if (!readString(jsCmd, "project_id", request.m_strProjectId) ||
        !readString(jsCmd, "account_id", request.m_strAccountId) ||
        !readUint64(jsCmd, "enrollment_generation",
                    request.m_u64EnrollmentGeneration) ||
        !readUint64(jsCmd, "leader_term", request.m_u64LeaderTerm)) {
        strError = "心跳命令字段缺失或类型错误";
        return false;
    }
    std::uint64_t u64LeaderEpoch = 0;
    std::uint64_t u64ConfIndex = 0;
    if (!readUint64(jsCmd, "leader_epoch", u64LeaderEpoch) ||
        !readUint64(jsCmd, "conf_index", u64ConfIndex)) {
        strError = "心跳命令缺少追加身份";
        return false;
    }
    (void)u64LeaderEpoch;
    (void)u64ConfIndex;  // append identity is enforced at append; apply checks entry term
    std::int64_t i64IdleSink = 0;
    if (!readInt64(jsCmd, "observed_monotonic_ms",
                   request.m_i64ObservedMonotonicMs) ||
        !readInt64(jsCmd, "now_monotonic_ms", i64NowMonotonicMs) ||
        !readInt64(jsCmd, "now_wall_ms", request.m_i64NowWallMs) ||
        !readInt64(jsCmd, "credential_expires_wall_ms",
                   request.m_i64CredentialExpiresWallMs) ||
        !readInt64(jsCmd, "credential_idle_expires_wall_ms", i64IdleSink) ||
        !readString(jsCmd, "session_digest", request.m_strSessionDigest)) {
        strError = "心跳命令字段缺失或类型错误";
        return false;
    }
    (void)i64IdleSink;
    const auto iterCapabilities = jsCmd.find("capabilities");
    if (iterCapabilities == jsCmd.end() || !iterCapabilities->is_object()) {
        strError = "心跳能力声明必须是对象";
        return false;
    }
    request.m_jsCapabilities = *iterCapabilities;
    if (dumpJson(request.m_jsCapabilities).size() > kMaxCapabilityBytes) {
        strError = "心跳能力声明超过上限";
        return false;
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public engine surface
// ---------------------------------------------------------------------------

EngineResult DistributedEngine::qcWorkerReadinessGet(
    const std::string &strAdminUserId, const std::string &strAdminSessionDigest,
    const std::string &strProjectId) {
    if (!ensureFreshRead()) {
        return readinessError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    MetaStateReadSnapshot snapshot = m_meta->beginReadSnapshot();
    if (!snapshot.valid()) {
        return readinessError(503, "database_unavailable", "一致快照不可用");
    }
    std::string strAuthCode;
    const AdminCheck admin = adminAllowedFromSnapshot(
        snapshot, m_config, strAdminUserId, strAdminSessionDigest, wallNowMs(),
        strAuthCode);
    if (admin == AdminCheck::kStorageError) {
        return readinessError(503, "state_unresolved", "管理员会话状态无法可靠读取");
    }
    if (admin == AdminCheck::kDenied) {
        return readinessError(strAuthCode == "forbidden" ? 403 : 401, strAuthCode,
                              strAuthCode == "forbidden" ? "需要平台管理员权限"
                                                         : "管理员会话无效");
    }
    if (!validId(strProjectId)) {
        return readinessError(400, "invalid_request", "项目 ID 非法");
    }
    const QcWorkerReadinessStoreReadResult read =
        readQcWorkerReadinessStore(snapshot, strProjectId);
    if (read.m_eStatus == QcWorkerReadinessStoreStatus::kAbsent) {
        return {200, {{"project_id", strProjectId}, {"enabled", false},
                      {"generation", 0}, {"account_ids", Json::array()}}};
    }
    if (read.m_eStatus == QcWorkerReadinessStoreStatus::kCorrupt ||
        read.m_eStatus == QcWorkerReadinessStoreStatus::kReadError ||
        read.m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest) {
        return readinessError(503, "state_unresolved", "登记状态无法可靠读取");
    }
    return {200, publicEnrollment(read.m_sEnrollment)};
}

EngineResult DistributedEngine::qcWorkerReadinessPut(
    const std::string &strAdminUserId, const std::string &strAdminSessionDigest,
    const std::string &strProjectId, const Json &jsRequest,
    const std::string &strIdempotencyKey) {
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return readinessError(400, "invalid_request",
                              "Idempotency-Key 必须是 1–128 个可打印 ASCII");
    }
    if (!exactKeys(jsRequest, {"expected_generation", "enabled", "account_ids"})) {
        return readinessError(400, "invalid_request", "登记请求字段不在白名单内");
    }
    std::uint64_t u64Expected = 0;
    bool bEnabled = false;
    std::vector<std::string> vAccounts;
    if (!readUint64(jsRequest, "expected_generation", u64Expected) ||
        !readBool(jsRequest, "enabled", bEnabled) ||
        !readStringArray(jsRequest, "account_ids", vAccounts)) {
        return readinessError(400, "invalid_request", "登记请求字段缺失或类型错误");
    }
    if (!bEnabled && !vAccounts.empty()) {
        return readinessError(400, "invalid_request", "disabled 登记必须使用空账户列表");
    }
    if (!validId(strProjectId)) {
        return readinessError(400, "invalid_request", "项目 ID 非法");
    }
    if (u64Expected == ~std::uint64_t{0}) {
        return readinessError(409, "conflict", "登记代次已耗尽");
    }
    if (m_raft == nullptr || !m_raft->isLeader()) {
        return readinessError(409, "not_leader", "管理员登记只在当前 Leader 提交");
    }
    const RaftNode::LineageAppendContext before = m_raft->lineageAppendContext();
    if (!before.m_bIsLeader || before.m_u64Term == 0 ||
        before.m_bSnapshotInstallPending || before.m_u64ConfPendingIndex != 0) {
        return readinessError(409, "not_leader", "Leader 任期未定");
    }
    if (!ensureFreshRead()) {
        return readinessError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    MetaStateReadSnapshot snapshot = m_meta->beginReadSnapshot();
    if (!snapshot.valid()) {
        return readinessError(503, "database_unavailable", "一致快照不可用");
    }
    const RaftNode::LineageAppendContext after = m_raft->lineageAppendContext();
    if (!after.m_bIsLeader || after.m_u64Term != before.m_u64Term ||
        after.m_u64LeaderEpoch != before.m_u64LeaderEpoch ||
        after.m_confCommitted.m_u64ConfIndex != before.m_confCommitted.m_u64ConfIndex ||
        after.m_bHaveActiveConf != before.m_bHaveActiveConf ||
        after.m_u64ActiveConfIndex != before.m_u64ActiveConfIndex ||
        after.m_bSnapshotInstallPending || after.m_u64ConfPendingIndex != 0) {
        return readinessError(409, "not_leader", "读取屏障期间 Leader/配置已变化");
    }
    std::string strAuthCode;
    const AdminCheck admin = adminAllowedFromSnapshot(
        snapshot, m_config, strAdminUserId, strAdminSessionDigest, wallNowMs(),
        strAuthCode);
    if (admin == AdminCheck::kStorageError) {
        return readinessError(503, "state_unresolved", "管理员会话状态无法可靠读取");
    }
    if (admin == AdminCheck::kDenied) {
        return readinessError(strAuthCode == "forbidden" ? 403 : 401, strAuthCode,
                              strAuthCode == "forbidden" ? "需要平台管理员权限"
                                                         : "管理员会话无效");
    }

    for (const std::string &strAccountId : vAccounts) {
        const AccountEligibility eligibility =
            accountEligibleForEnrollment(snapshot, strProjectId, strAccountId);
        if (eligibility == AccountEligibility::kStorageError) {
            return readinessError(503, "state_unresolved", "账户授权读取失败");
        }
        if (eligibility != AccountEligibility::kOk) {
            return readinessError(400, "invalid_request",
                                  "登记账户必须是已存在、未禁用、非管理员且仍有 data.convert");
        }
    }

    QcWorkerReadinessEnrollmentUpdateRequest request;
    request.m_strProjectId = strProjectId;
    request.m_u64ExpectedGeneration = u64Expected;
    request.m_u64NewGeneration = u64Expected + 1;
    request.m_bEnabled = bEnabled;
    request.m_vAccountIds = vAccounts;
    const QcWorkerReadinessStoreWriteResult precheck =
        buildQcWorkerReadinessEnrollmentUpdate(snapshot, request);
    if (precheck.m_eStatus == QcWorkerReadinessStoreStatus::kCorrupt ||
        precheck.m_eStatus == QcWorkerReadinessStoreStatus::kReadError) {
        return readinessError(503, "state_unresolved", "登记状态无法可靠读取");
    }
    if (precheck.m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest) {
        return readinessError(400, "invalid_request", precheck.m_strMessage);
    }
    if (precheck.m_eStatus == QcWorkerReadinessStoreStatus::kConflict) {
        return readinessError(409, "conflict", precheck.m_strMessage);
    }

    Json jsFingerprint = {{"project_id", strProjectId},
                          {"expected_generation", u64Expected},
                          {"enabled", bEnabled},
                          {"account_ids", vAccounts}};
    Json jsCmd = {
        {"op", cmd::kQcWorkerReadinessSetV1},
        {"cv", cmd::kQcWorkerReadinessCommandVersion},
        {"project_id", strProjectId},
        {"expected_generation", u64Expected},
        {"new_generation", u64Expected + 1},
        {"enabled", bEnabled},
        {"account_ids", vAccounts},
        {"leader_term", after.m_u64Term},
        {"leader_epoch", after.m_u64LeaderEpoch},
        {"conf_index", after.m_confCommitted.m_u64ConfIndex},
        {"source", cmd::kAdminSourceOnline},
        {"operator_user_id", strAdminUserId},
        {"session_digest", strAdminSessionDigest},
        {"now_ms", wallNowMs()},
        {"idempotency_tenant", std::string("qc-worker-readiness:") + strProjectId},
        {"idempotency_key", strIdempotencyKey},
        {"idempotency_fingerprint", idempotencyFingerprint(jsFingerprint)}};
    return translateReadinessCommit(commit(dumpJson(jsCmd)));
}

EngineResult DistributedEngine::qcWorkerReadinessHeartbeat(
    const std::string &strSessionDigest, const Json &jsRequest) {
    // 1. parse / size / field whitelist.
    if (!exactKeys(jsRequest, {"capabilities"})) {
        return readinessError(400, "invalid_request", "心跳正文只允许 capabilities");
    }
    const Json &jsCapabilities = jsRequest["capabilities"];
    if (!jsCapabilities.is_object()) {
        return readinessError(400, "invalid_request", "capabilities 必须是对象");
    }
    if (dumpJson(jsCapabilities).size() > kMaxCapabilityBytes) {
        return readinessError(400, "invalid_request", "capabilities 超过 16 KiB");
    }

    // 2. No-touch auth from a local business snapshot. No Raft append, no last_seen touch.
    MetaStateReadSnapshot authSnapshot = m_meta->beginReadSnapshot();
    if (!authSnapshot.valid()) {
        return readinessError(503, "database_unavailable", "一致快照不可用");
    }
    std::string strSessionRaw;
    if (authSnapshot.get(MetaState::cfMeta(), keyWebSession(strSessionDigest),
                         strSessionRaw) != MetaStateReadSnapshot::LookupStatus::kOk) {
        return readinessError(401, "unauthorized", "会话无效");
    }
    const auto optSession = decodeWebSession(strSessionRaw);
    if (!optSession.has_value() || optSession->m_strKind != "program" ||
        optSession->m_strProjectId.empty() || optSession->m_strUserId.empty()) {
        return readinessError(401, "unauthorized",
                              "只接受项目绑定的 program Bearer 会话");
    }
    const std::string strProjectId = optSession->m_strProjectId;
    const std::string strAccountId = optSession->m_strUserId;
    const std::int64_t i64NowWallMs = wallNowMs();
    const AuthFacts ingressAuth = readIngressAuthFacts(
        authSnapshot, m_config, strProjectId, strAccountId, strSessionDigest,
        i64NowWallMs);
    if (ingressAuth.m_eStatus == AuthReadStatus::kStorageError ||
        ingressAuth.m_eStatus == AuthReadStatus::kUnknown) {
        return readinessError(503, "state_unresolved", "会话认证状态无法可靠读取");
    }
    if (ingressAuth.m_eStatus == AuthReadStatus::kRevoked) {
        return readinessError(401, "unauthorized", "会话已失效");
    }
    if (ingressAuth.m_eStatus == AuthReadStatus::kNotGranted) {
        return readinessError(403, "forbidden", "账户无项目 data.convert");
    }

    // 3. Leader determination after auth, as the contract orders.
    if (m_raft == nullptr || !m_raft->isLeader()) {
        return readinessError(409, "not_leader", "QC 就绪心跳只在当前 Leader 受理");
    }
    const RaftNode::LineageAppendContext before = m_raft->lineageAppendContext();
    if (!before.m_bIsLeader || before.m_u64Term == 0 ||
        before.m_bSnapshotInstallPending || before.m_u64ConfPendingIndex != 0) {
        return readinessError(409, "not_leader", "Leader 任期未定");
    }

    // 4. Fresh business read under the same leadership, then recheck the Raft context.
    if (!ensureFreshRead()) {
        return readinessError(503, "database_unavailable", "元数据未跟上 Leader，请重试");
    }
    MetaStateReadSnapshot snapshot = m_meta->beginReadSnapshot();
    if (!snapshot.valid()) {
        return readinessError(503, "database_unavailable", "一致快照不可用");
    }
    const RaftNode::LineageAppendContext after = m_raft->lineageAppendContext();
    if (!after.m_bIsLeader || after.m_u64Term != before.m_u64Term ||
        after.m_u64LeaderEpoch != before.m_u64LeaderEpoch ||
        after.m_confCommitted.m_u64ConfIndex != before.m_confCommitted.m_u64ConfIndex ||
        after.m_bHaveActiveConf != before.m_bHaveActiveConf ||
        after.m_u64ActiveConfIndex != before.m_u64ActiveConfIndex ||
        after.m_bSnapshotInstallPending || after.m_u64ConfPendingIndex != 0) {
        return readinessError(409, "not_leader", "读取屏障期间 Leader/配置已变化");
    }
    const std::int64_t i64NowMonotonicMs = steadyNowMs();
    const std::int64_t i64TermStartedMs =
        after.m_i64LeaderTermStartedMonotonicMs;
    if (i64NowMonotonicMs <= 0 || i64NowWallMs <= 0 || i64TermStartedMs <= 0 ||
        i64TermStartedMs > i64NowMonotonicMs) {
        return readinessError(503, "clock_unresolved", "服务端时钟证据不完整");
    }

    const QcWorkerReadinessStoreReadResult read =
        readQcWorkerReadinessStore(snapshot, strProjectId);
    if (read.m_eStatus == QcWorkerReadinessStoreStatus::kAbsent) {
        return readinessError(409, "disabled", "项目未 opt-in QC Worker 就绪");
    }
    if (read.m_eStatus != QcWorkerReadinessStoreStatus::kOk) {
        return readinessError(503, "state_unresolved", "登记状态无法可靠读取");
    }
    if (!read.m_sEnrollment.m_bEnabled) {
        return readinessError(409, "disabled", "项目未 opt-in QC Worker 就绪");
    }
    bool bEnrolled = false;
    for (const std::string &strEnrolled : read.m_sEnrollment.m_vAccountIds) {
        if (strEnrolled == strAccountId) {
            bEnrolled = true;
            break;
        }
    }
    if (!bEnrolled) {
        return readinessError(403, "not_enrolled", "账户不在项目就绪登记中");
    }

    QcWorkerReadinessHeartbeatWriteRequest request;
    request.m_strProjectId = strProjectId;
    request.m_strAccountId = strAccountId;
    request.m_u64EnrollmentGeneration = read.m_sEnrollment.m_u64Generation;
    request.m_u64LeaderTerm = after.m_u64Term;
    request.m_i64ObservedMonotonicMs = i64NowMonotonicMs;
    request.m_i64NowWallMs = i64NowWallMs;
    request.m_i64CredentialExpiresWallMs =
        ingressAuth.m_i64CredentialExpiresWallMs;
    request.m_strSessionDigest = strSessionDigest;
    request.m_jsCapabilities = jsCapabilities;
    const QcWorkerReadinessStoreWriteResult precheck =
        buildQcWorkerReadinessHeartbeatWrite(snapshot, request);
    if (precheck.m_eStatus == QcWorkerReadinessStoreStatus::kReplayed) {
        return {204, Json::object()};
    }
    if (precheck.m_eStatus == QcWorkerReadinessStoreStatus::kRefreshTooSoon) {
        return readinessError(429, "rate_limited", "同一账户 30 秒内重复心跳");
    }
    if (precheck.m_eStatus == QcWorkerReadinessStoreStatus::kConflict) {
        return readinessError(409, "conflict", precheck.m_strMessage);
    }
    if (precheck.m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest ||
        precheck.m_eStatus == QcWorkerReadinessStoreStatus::kNotEnrolled ||
        precheck.m_eStatus == QcWorkerReadinessStoreStatus::kDisabled ||
        precheck.m_eStatus == QcWorkerReadinessStoreStatus::kGenerationMismatch) {
        return readinessError(409, "conflict", precheck.m_strMessage);
    }
    if (precheck.m_eStatus != QcWorkerReadinessStoreStatus::kStored) {
        return readinessError(503, "state_unresolved", "心跳预检不可用");
    }

    // 5. Leader-local admission / rate. Rejections never consume a token.
    const QcWorkerHeartbeatFenceResult fence = m_qcWorkerHeartbeatFence.tryAdmit(
        strProjectId, strAccountId, after.m_u64Term, i64NowMonotonicMs);
    if (!fence.admitted()) {
        if (fence.m_eStatus == QcWorkerHeartbeatFenceStatus::kRefreshTooSoon ||
            fence.m_eStatus == QcWorkerHeartbeatFenceStatus::kRateLimited ||
            fence.m_eStatus == QcWorkerHeartbeatFenceStatus::kCapacityFull) {
            return readinessError(429, "rate_limited", "心跳准入限流");
        }
        return readinessError(409, "conflict", "心跳准入失败关闭");
    }

    Json jsCmd = {
        {"op", cmd::kQcWorkerHeartbeatV1},
        {"cv", cmd::kQcWorkerReadinessCommandVersion},
        {"project_id", strProjectId},
        {"account_id", strAccountId},
        {"enrollment_generation", read.m_sEnrollment.m_u64Generation},
        {"leader_term", after.m_u64Term},
        {"leader_epoch", after.m_u64LeaderEpoch},
        {"conf_index", after.m_confCommitted.m_u64ConfIndex},
        {"observed_monotonic_ms", i64NowMonotonicMs},
        {"now_monotonic_ms", i64NowMonotonicMs},
        {"now_wall_ms", i64NowWallMs},
        {"credential_expires_wall_ms", ingressAuth.m_i64CredentialExpiresWallMs},
        {"credential_idle_expires_wall_ms",
         ingressAuth.m_i64CredentialIdleExpiresWallMs},
        {"session_digest", strSessionDigest},
        {"capabilities", jsCapabilities}};
    // Merge step 5: `commit` uses the frozen identity above as RaftNode::AppendIdentity
    // and refuses the Follower forward branch for this op.
    const EngineResult result = translateReadinessCommit(commit(dumpJson(jsCmd)));
    if (result.m_nStatus == 200) return {204, Json::object()};
    return result;
}

// ---------------------------------------------------------------------------
// Readiness advisory: capture -> barrier -> one snapshot -> recheck
// ---------------------------------------------------------------------------

Json DistributedEngine::qcWorkerReadinessAdvisory(const std::string &strProjectId) {
    if (m_raft == nullptr || !m_raft->isLeader()) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonLeaderUnresolved));
    }
    const RaftNode::LineageAppendContext before = m_raft->lineageAppendContext();
    if (!before.m_bIsLeader || before.m_u64Term == 0 ||
        before.m_bSnapshotInstallPending || before.m_u64ConfPendingIndex != 0) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonLeaderUnresolved));
    }
    if (!ensureFreshRead()) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonStateUnresolved));
    }
    // One RocksDB business snapshot. MetaState snapshot term/commitIndex are
    // snapshot/restore metadata, not live Raft proof; they are deliberately unused.
    MetaStateReadSnapshot snapshot = m_meta->beginReadSnapshot();
    if (!snapshot.valid()) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonStateUnresolved));
    }
    const RaftNode::LineageAppendContext after = m_raft->lineageAppendContext();
    if (!after.m_bIsLeader || after.m_u64Term != before.m_u64Term ||
        after.m_u64LeaderEpoch != before.m_u64LeaderEpoch ||
        after.m_confCommitted.m_u64ConfIndex != before.m_confCommitted.m_u64ConfIndex ||
        after.m_bHaveActiveConf != before.m_bHaveActiveConf ||
        after.m_u64ActiveConfIndex != before.m_u64ActiveConfIndex ||
        after.m_bSnapshotInstallPending || after.m_u64ConfPendingIndex != 0) {
        // Leader/term/config changed while the read was in flight: no known result.
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonLeaderUnresolved));
    }
    const std::int64_t i64NowMonotonicMs = steadyNowMs();
    const std::int64_t i64NowWallMs = wallNowMs();
    const std::int64_t i64TermStartedMs =
        after.m_i64LeaderTermStartedMonotonicMs;
    if (i64NowMonotonicMs <= 0 || i64NowWallMs <= 0 || i64TermStartedMs <= 0 ||
        i64TermStartedMs > i64NowMonotonicMs) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonClockUnresolved));
    }

    const ConfigFacts config = readConfigFacts(snapshot, strProjectId);
    if (!config.m_bResolved) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonStateUnresolved));
    }
    if (config.m_eState == QcWorkerReadinessConfigState::kDisabled) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonDisabled));
    }
    if (config.m_eState == QcWorkerReadinessConfigState::kPaused) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonPaused));
    }
    if (config.m_eState == QcWorkerReadinessConfigState::kInvalid) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonConfigInvalid));
    }
    if (config.m_eState == QcWorkerReadinessConfigState::kMismatch) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonConfigMismatch));
    }

    const QcWorkerReadinessStoreReadResult read =
        readQcWorkerReadinessStore(snapshot, strProjectId);
    if (read.m_eStatus == QcWorkerReadinessStoreStatus::kAbsent) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonDisabled));
    }
    if (read.m_eStatus != QcWorkerReadinessStoreStatus::kOk) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonStateUnresolved));
    }
    if (!read.m_sEnrollment.m_bEnabled) {
        return readinessDecisionJson(
            detail::unknownQcWorkerReadiness(kQcWorkerReadinessReasonDisabled));
    }

    QcWorkerReadinessInput input;
    input.m_eConfig = QcWorkerReadinessConfigState::kActive;
    input.m_u64LeaderTerm = after.m_u64Term;
    input.m_i64NowMonotonicMs = i64NowMonotonicMs;
    input.m_i64NowWallMs = i64NowWallMs;
    input.m_i64CurrentTermStartedMonotonicMs = i64TermStartedMs;
    input.m_enrollment.m_strProjectId = strProjectId;
    input.m_enrollment.m_u64Generation = read.m_sEnrollment.m_u64Generation;
    input.m_enrollment.m_vAccounts.clear();
    for (const std::string &strAccountId : read.m_sEnrollment.m_vAccountIds) {
        QcWorkerReadinessEnrolledAccount account;
        account.m_strAccountId = strAccountId;
        input.m_enrollment.m_vAccounts.push_back(std::move(account));
    }
    for (const QcWorkerReadinessStoredHeartbeat &stored : read.m_vHeartbeats) {
        for (QcWorkerReadinessEnrolledAccount &account : input.m_enrollment.m_vAccounts) {
            if (account.m_strAccountId != stored.m_strAccountId) continue;
            account.m_bHasHeartbeat = true;
            account.m_sHeartbeat.m_u64EnrollmentGeneration =
                stored.m_u64EnrollmentGeneration;
            account.m_sHeartbeat.m_u64LeaderTerm = stored.m_u64LeaderTerm;
            account.m_sHeartbeat.m_i64ObservedMonotonicMs =
                stored.m_i64ObservedMonotonicMs;
            account.m_sHeartbeat.m_bCredentialExpiryResolved =
                stored.m_i64CredentialExpiresWallMs > 0;
            account.m_sHeartbeat.m_i64CredentialExpiresWallMs =
                stored.m_i64CredentialExpiresWallMs;
            const AuthFacts auth = readIngressAuthFacts(
                snapshot, m_config, strProjectId, stored.m_strAccountId,
                stored.m_strSessionDigest, i64NowWallMs);
            switch (auth.m_eStatus) {
                case AuthReadStatus::kValid:
                    account.m_sHeartbeat.m_eAuth = QcWorkerReadinessAuthState::kValid;
                    break;
                case AuthReadStatus::kRevoked:
                    account.m_sHeartbeat.m_eAuth =
                        QcWorkerReadinessAuthState::kRevoked;
                    break;
                case AuthReadStatus::kNotGranted:
                    account.m_sHeartbeat.m_eAuth =
                        QcWorkerReadinessAuthState::kNotGranted;
                    break;
                case AuthReadStatus::kUnknown:
                case AuthReadStatus::kStorageError:
                default:
                    account.m_sHeartbeat.m_eAuth =
                        QcWorkerReadinessAuthState::kUnknown;
                    break;
            }
            // Explicit stored absolute expiry is the identity of the accepted row; if the
            // current session explains a different explicit expiry, fail closed.
            if (auth.m_bExpiryResolved &&
                auth.m_i64CredentialExpiresWallMs > 0 &&
                auth.m_i64CredentialExpiresWallMs !=
                    stored.m_i64CredentialExpiresWallMs) {
                account.m_sHeartbeat.m_eAuth = QcWorkerReadinessAuthState::kUnknown;
            }
            account.m_sHeartbeat.m_eCapability =
                stored.m_jsCapabilities.is_object() &&
                        conversionCapabilitiesMatch(config.m_jsRequiredCapabilities,
                                                    stored.m_jsCapabilities)
                    ? QcWorkerReadinessCapability::kCompatible
                    : QcWorkerReadinessCapability::kIncompatible;
            break;
        }
    }

    const QcWorkerReadinessDecision decision = evaluateQcWorkerReadiness(input);
    return readinessDecisionJson(decision);
}

// ---------------------------------------------------------------------------
// Apply: enrollment
// ---------------------------------------------------------------------------

std::string DistributedEngine::applyQcWorkerReadinessEnrollment(const Json &jsCmd,
                                                                uint64_t u64Index) {
    (void)u64Index;
    QcWorkerReadinessEnrollmentUpdateRequest request;
    std::string strError;
    if (!readEnrollmentCommand(jsCmd, request, strError)) {
        return applyResult(false, "invalid_request", strError, Json::object());
    }
    if (stringOrEmpty(jsCmd, "source") != cmd::kAdminSourceOnline) {
        return applyResult(false, "invalid_request", "登记只接受在线管理员来源",
                           Json::object());
    }
    std::int64_t i64NowWallMs = 0;
    if (!readInt64(jsCmd, "now_ms", i64NowWallMs)) {
        return applyResult(false, "invalid_request", "登记命令缺少 now_ms",
                           Json::object());
    }
    MetaStateReadSnapshot snapshot = m_meta->beginReadSnapshot();
    if (!snapshot.valid()) {
        return applyStorageFailureResult("登记快照不可用");
    }
    std::string strCode;
    const AdminCheck admin = readApplyAdminCheck(
        snapshot, stringOrEmpty(jsCmd, "operator_user_id"),
        stringOrEmpty(jsCmd, "session_digest"), i64NowWallMs, strCode);
    if (admin == AdminCheck::kStorageError) {
        return applyStorageFailureResult("管理员会话状态无法可靠读取");
    }
    if (admin == AdminCheck::kDenied) {
        return applyResult(false, strCode.empty() ? "forbidden" : strCode,
                           "管理员身份复核失败", Json::object());
    }

    Json jsReplay;
    const IdemApplyRead idem =
        readIdempotencyForApply(snapshot, jsCmd, jsReplay, strError);
    if (idem == IdemApplyRead::kStorageError) {
        return applyStorageFailureResult(strError);
    }
    if (idem == IdemApplyRead::kInvalid) {
        return applyResult(false, "invalid_request", strError, Json::object());
    }
    if (idem == IdemApplyRead::kConflict) {
        return applyResult(false, "idempotency_conflict", strError, Json::object());
    }
    if (idem == IdemApplyRead::kReplay) {
        return applyResult(true, std::string(), std::string(), jsReplay);
    }

    for (const std::string &strAccountId : request.m_vAccountIds) {
        const AccountEligibility eligibility =
            accountEligibleForEnrollment(snapshot, request.m_strProjectId,
                                         strAccountId);
        if (eligibility == AccountEligibility::kStorageError) {
            return applyStorageFailureResult("登记账户授权读取失败");
        }
        if (eligibility != AccountEligibility::kOk) {
            return applyResult(
                false, "invalid_request",
                "登记账户必须是已存在、未禁用、非管理员且仍有 data.convert",
                Json::object());
        }
    }
    const QcWorkerReadinessStoreWriteResult write =
        buildQcWorkerReadinessEnrollmentUpdate(snapshot, request);
    if (write.m_eStatus == QcWorkerReadinessStoreStatus::kReplayed) {
        return applyResult(true, std::string(), std::string(),
                           {{"project_id", request.m_strProjectId},
                            {"enabled", request.m_bEnabled},
                            {"generation", request.m_u64NewGeneration},
                            {"account_ids", request.m_vAccountIds}});
    }
    if (write.m_eStatus == QcWorkerReadinessStoreStatus::kConflict) {
        return applyResult(false, "conflict", write.m_strMessage, Json::object());
    }
    if (write.m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest) {
        return applyResult(false, "invalid_request", write.m_strMessage, Json::object());
    }
    if (write.m_eStatus == QcWorkerReadinessStoreStatus::kCorrupt ||
        write.m_eStatus == QcWorkerReadinessStoreStatus::kReadError) {
        return applyStorageFailureResult("登记状态无法可靠读取");
    }
    if (write.m_eStatus != QcWorkerReadinessStoreStatus::kStored) {
        return applyStorageFailureResult("登记写集合未就绪");
    }
    Json jsResponse = {{"project_id", request.m_strProjectId},
                       {"enabled", request.m_bEnabled},
                       {"generation", request.m_u64NewGeneration},
                       {"account_ids", request.m_vAccountIds}};
    std::vector<MetaState::RawWrite> vWrites = write.m_vWrites;
    appendIdempotencyWrite(vWrites, jsCmd, dumpJson(jsResponse));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("登记记录落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

// ---------------------------------------------------------------------------
// Apply: heartbeat (entry term frozen by RaftNode; never re-read under lock)
// ---------------------------------------------------------------------------

std::string DistributedEngine::applyQcWorkerReadinessHeartbeat(
    const Json &jsCmd, uint64_t u64Index, uint64_t u64EntryTerm) {
    (void)u64Index;
    QcWorkerReadinessHeartbeatWriteRequest request;
    std::int64_t i64NowMonotonicMs = 0;
    std::int64_t i64CredentialIdleExpiresWallMs = 0;
    std::string strError;
    if (!readHeartbeatCommand(jsCmd, request, i64NowMonotonicMs, strError)) {
        return applyResult(false, "invalid_request", strError, Json::object());
    }
    if (!readInt64(jsCmd, "credential_idle_expires_wall_ms",
                   i64CredentialIdleExpiresWallMs)) {
        return applyResult(false, "invalid_request", "心跳命令缺少空闲到期",
                           Json::object());
    }
    // Contract term check: frozen command term vs the committed log entry term passed
    // by RaftNode. Never compare with current role/term and never take m_mtxRaft.
    if (u64EntryTerm == 0 || request.m_u64LeaderTerm != u64EntryTerm) {
        return applyResult(false, "term_mismatch",
                           "心跳冻结任期与已提交日志条目任期不一致", Json::object());
    }
    if (i64NowMonotonicMs <= 0 ||
        request.m_i64ObservedMonotonicMs > i64NowMonotonicMs ||
        request.m_i64NowWallMs <= 0 ||
        request.m_i64CredentialExpiresWallMs <= request.m_i64NowWallMs ||
        i64CredentialIdleExpiresWallMs <= request.m_i64NowWallMs) {
        return applyResult(false, "clock_unresolved", "心跳时钟或凭据到期不成立",
                           Json::object());
    }

    MetaStateReadSnapshot snapshot = m_meta->beginReadSnapshot();
    if (!snapshot.valid()) {
        return applyStorageFailureResult("心跳快照不可用");
    }
    const QcWorkerReadinessStoreReadResult read =
        readQcWorkerReadinessStore(snapshot, request.m_strProjectId);
    if (read.m_eStatus == QcWorkerReadinessStoreStatus::kAbsent) {
        return applyResult(false, "disabled", "项目未 opt-in", Json::object());
    }
    if (read.m_eStatus != QcWorkerReadinessStoreStatus::kOk) {
        return applyStorageFailureResult("登记状态无法可靠读取");
    }
    if (!read.m_sEnrollment.m_bEnabled) {
        return applyResult(false, "disabled", "项目未 opt-in", Json::object());
    }
    if (request.m_u64EnrollmentGeneration !=
        read.m_sEnrollment.m_u64Generation) {
        return applyResult(false, "generation_mismatch", "登记代次不符",
                           Json::object());
    }
    bool bEnrolled = false;
    for (const std::string &strEnrolled : read.m_sEnrollment.m_vAccountIds) {
        if (strEnrolled == request.m_strAccountId) {
            bEnrolled = true;
            break;
        }
    }
    if (!bEnrolled) {
        return applyResult(false, "not_enrolled", "账户不在登记中", Json::object());
    }
    const AuthFacts auth = readApplyAuthFacts(
        snapshot, request.m_strProjectId, request.m_strAccountId,
        request.m_strSessionDigest, request.m_i64NowWallMs,
        request.m_i64CredentialExpiresWallMs, i64CredentialIdleExpiresWallMs);
    if (auth.m_eStatus == AuthReadStatus::kStorageError ||
        auth.m_eStatus == AuthReadStatus::kUnknown) {
        return applyStorageFailureResult("心跳会话或授权状态无法可靠读取");
    }
    if (auth.m_eStatus == AuthReadStatus::kRevoked) {
        return applyResult(false, "unauthorized", "会话已撤销或账户不可用",
                           Json::object());
    }
    if (auth.m_eStatus == AuthReadStatus::kNotGranted) {
        return applyResult(false, "forbidden", "账户已无项目 data.convert",
                           Json::object());
    }
    if (auth.m_eStatus != AuthReadStatus::kValid || !auth.m_bExpiryResolved) {
        return applyStorageFailureResult("心跳认证状态不可解释");
    }

    const QcWorkerReadinessStoreWriteResult write =
        buildQcWorkerReadinessHeartbeatWrite(snapshot, request);
    if (write.m_eStatus == QcWorkerReadinessStoreStatus::kReplayed) {
        return applyResult(true, std::string(), std::string(), Json::object());
    }
    if (write.m_eStatus == QcWorkerReadinessStoreStatus::kRefreshTooSoon) {
        return applyResult(false, "rate_limited", write.m_strMessage, Json::object());
    }
    if (write.m_eStatus == QcWorkerReadinessStoreStatus::kConflict) {
        return applyResult(false, "conflict", write.m_strMessage, Json::object());
    }
    if (write.m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest ||
        write.m_eStatus == QcWorkerReadinessStoreStatus::kNotEnrolled ||
        write.m_eStatus == QcWorkerReadinessStoreStatus::kDisabled ||
        write.m_eStatus == QcWorkerReadinessStoreStatus::kGenerationMismatch) {
        return applyResult(false, "conflict", write.m_strMessage, Json::object());
    }
    if (write.m_eStatus != QcWorkerReadinessStoreStatus::kStored) {
        return applyStorageFailureResult("心跳写集合未就绪");
    }
    if (!m_meta->applyBatch(write.m_vWrites)) {
        return applyStorageFailureResult("心跳记录落盘失败");
    }
    return applyResult(true, std::string(), std::string(), Json::object());
}

}  // namespace engine
}  // namespace sp
