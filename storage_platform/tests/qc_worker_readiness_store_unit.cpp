/**
 * @file qc_worker_readiness_store_unit.cpp
 * @brief QC Worker 就绪登记/心跳存储原语的确定性单测。
 *
 * 覆盖：登记 absent/corrupt 区分、CAS/单调代次/完全重放、账户上限与唯一性、更新时删除
 * 旧心跳、心跳代次/在册校验、30s 含界节奏、同任期回退/同刻冲突、跨任期/跨代次不比较
 * 单调时间、凭据到期/能力/摘要边界、有界扫描与严格损坏。使用真实 MetaState，但不启动
 * 引擎、不读网络/真实时钟，不持久化任何 bearer 原文。
 */

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "common/config.h"
#include "common/jsonutil.h"
#include "engine/metastate.h"
#include "engine/qc_worker_readiness_store.h"

namespace {

using namespace sp;
using namespace sp::engine;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

const std::string kProject = "project-a";
const std::string kOtherProject = "project-b";
const std::string kAccountA = "account-a";
const std::string kAccountB = "account-b";
const std::string kAccountC = "account-c";
const std::string kDigestA(64, 'a');
const std::string kDigestB(64, 'b');
constexpr std::int64_t kObservedMs = 100'000;
constexpr std::int64_t kNowWallMs = 1'800'000'000'000;
constexpr std::int64_t kCredentialExpiresWallMs = kNowWallMs + 600'000;

Config makeConfig(const std::filesystem::path &pathRoot) {
    Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

std::filesystem::path makeRoot(const std::string &strName) {
    return std::filesystem::path("/tmp/opencode") /
           ("sp-qc-worker-readiness-store-" + strName + "-" +
            std::to_string(static_cast<long long>(::getpid())));
}

void resetRoot(const std::filesystem::path &pathRoot) {
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
}

QcWorkerReadinessStoreReadResult readState(MetaState &meta,
                                           const std::string &strProject) {
    MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    return readQcWorkerReadinessStore(snapshot, strProject);
}

QcWorkerReadinessStoreWriteResult buildEnrollment(
    MetaState &meta, const QcWorkerReadinessEnrollmentUpdateRequest &request) {
    MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    return buildQcWorkerReadinessEnrollmentUpdate(snapshot, request);
}

QcWorkerReadinessStoreWriteResult buildHeartbeat(
    MetaState &meta, const QcWorkerReadinessHeartbeatWriteRequest &request) {
    MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
    return buildQcWorkerReadinessHeartbeatWrite(snapshot, request);
}

QcWorkerReadinessEnrollmentUpdateRequest enrollmentRequest(
    const std::string &strProject, std::uint64_t u64ExpectedGeneration,
    std::uint64_t u64NewGeneration, const std::vector<std::string> &vAccountIds,
    bool bEnabled = true) {
    QcWorkerReadinessEnrollmentUpdateRequest request;
    request.m_strProjectId = strProject;
    request.m_u64ExpectedGeneration = u64ExpectedGeneration;
    request.m_u64NewGeneration = u64NewGeneration;
    request.m_bEnabled = bEnabled;
    request.m_vAccountIds = vAccountIds;
    return request;
}

QcWorkerReadinessHeartbeatWriteRequest heartbeatRequest(
    const std::string &strAccount, std::uint64_t u64Generation,
    std::uint64_t u64Term, std::int64_t i64ObservedMs) {
    QcWorkerReadinessHeartbeatWriteRequest request;
    request.m_strProjectId = kProject;
    request.m_strAccountId = strAccount;
    request.m_u64EnrollmentGeneration = u64Generation;
    request.m_u64LeaderTerm = u64Term;
    request.m_i64ObservedMonotonicMs = i64ObservedMs;
    request.m_i64NowWallMs = kNowWallMs;
    request.m_i64CredentialExpiresWallMs = kCredentialExpiresWallMs;
    request.m_strSessionDigest = kDigestA;
    request.m_jsCapabilities = Json::object();
    return request;
}

bool applyWrites(MetaState &meta, const std::vector<MetaState::RawWrite> &vWrites,
                 const std::string &strWhat) {
    const bool bOk = meta.applyBatch(vWrites);
    check(bOk, strWhat);
    return bOk;
}

bool applyBuilt(MetaState &meta,
                const QcWorkerReadinessStoreWriteResult &result,
                const std::string &strWhat) {
    check(result.m_eStatus == QcWorkerReadinessStoreStatus::kStored,
          strWhat + "：stored");
    if (result.m_eStatus != QcWorkerReadinessStoreStatus::kStored) return false;
    return applyWrites(meta, result.m_vWrites, strWhat + "：落盘");
}

void seedEnrollment(MetaState &meta, std::uint64_t u64Generation,
                    const std::vector<std::string> &vAccounts,
                    const std::string &strWhat) {
    const std::uint64_t u64Expected = u64Generation == 1 ? 0 : u64Generation - 1;
    const QcWorkerReadinessStoreWriteResult built =
        buildEnrollment(meta, enrollmentRequest(kProject, u64Expected, u64Generation,
                                                vAccounts));
    (void)applyBuilt(meta, built, strWhat);
}

void testEnrollmentLifecycle() {
    const std::filesystem::path pathRoot = makeRoot("enrollment");
    resetRoot(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "unit-qc-store-enrollment");
        meta.open();

        QcWorkerReadinessStoreReadResult read = readState(meta, kProject);
        check(read.m_eStatus == QcWorkerReadinessStoreStatus::kAbsent,
              "初始未登记 -> absent");

        const QcWorkerReadinessStoreWriteResult initial = buildEnrollment(
            meta, enrollmentRequest(kProject, 0, 1, {kAccountA, kAccountB}));
        check(initial.m_eStatus == QcWorkerReadinessStoreStatus::kStored &&
                  initial.m_vWrites.size() == 1,
              "首建登记：写一条");
        check(applyBuilt(meta, initial, "首建登记"), "首建登记落盘");

        read = readState(meta, kProject);
        check(read.m_eStatus == QcWorkerReadinessStoreStatus::kOk &&
                  read.m_sEnrollment.m_bEnabled &&
                  read.m_sEnrollment.m_u64Generation == 1 &&
                  read.m_sEnrollment.m_vAccountIds ==
                      std::vector<std::string>({kAccountA, kAccountB}) &&
                  read.m_vHeartbeats.empty(),
              "读取 enabled 登记与空心跳");

        const QcWorkerReadinessStoreWriteResult replay = buildEnrollment(
            meta, enrollmentRequest(kProject, 0, 1, {kAccountA, kAccountB}));
        check(replay.m_eStatus == QcWorkerReadinessStoreStatus::kReplayed &&
                  replay.m_vWrites.empty(),
              "完全相同目标 -> replayed 且无写");

        const QcWorkerReadinessStoreWriteResult stale = buildEnrollment(
            meta, enrollmentRequest(kProject, 0, 2, {kAccountA, kAccountC}));
        check(stale.m_eStatus == QcWorkerReadinessStoreStatus::kConflict,
              "过期 expected 代次 -> conflict");

        const QcWorkerReadinessStoreWriteResult sameGeneration = buildEnrollment(
            meta, enrollmentRequest(kProject, 1, 1, {kAccountC}));
        check(sameGeneration.m_eStatus == QcWorkerReadinessStoreStatus::kConflict,
              "新代次不前进 -> conflict");

        // 先为两个账户写心跳，再更新登记，验证旧行随代次前进被删除。
        check(applyBuilt(meta, buildHeartbeat(meta,
                                              heartbeatRequest(kAccountA, 1, 10,
                                                               kObservedMs)),
                         "A 心跳"),
              "A 心跳落盘");
        check(applyBuilt(meta, buildHeartbeat(meta,
                                              heartbeatRequest(kAccountB, 1, 10,
                                                               kObservedMs)),
                         "B 心跳"),
              "B 心跳落盘");
        read = readState(meta, kProject);
        check(read.m_eStatus == QcWorkerReadinessStoreStatus::kOk &&
                  read.m_vHeartbeats.size() == 2,
              "更新前有两条心跳");

        const QcWorkerReadinessStoreWriteResult update = buildEnrollment(
            meta, enrollmentRequest(kProject, 1, 2, {kAccountA, kAccountC}));
        check(update.m_eStatus == QcWorkerReadinessStoreStatus::kStored &&
                  update.m_vWrites.size() == 3,
              "登记更新：1 条登记 + 2 条旧心跳删除");
        check(applyBuilt(meta, update, "登记更新"), "登记更新落盘");

        read = readState(meta, kProject);
        check(read.m_eStatus == QcWorkerReadinessStoreStatus::kOk &&
                  read.m_sEnrollment.m_bEnabled &&
                  read.m_sEnrollment.m_u64Generation == 2 &&
                  read.m_sEnrollment.m_vAccountIds ==
                      std::vector<std::string>({kAccountA, kAccountC}) &&
                  read.m_vHeartbeats.empty(),
              "更新后旧心跳清空且账户集合替换");
        check(!meta
                   .getGeneric(MetaState::cfMeta(),
                               qcWorkerReadinessHeartbeatKey(kProject, kAccountB))
                   .has_value(),
              "被移除账户的心跳键已删除");

        const QcWorkerReadinessStoreWriteResult tooMany = buildEnrollment(
            meta, enrollmentRequest(kProject, 2, 3,
                                    std::vector<std::string>(
                                        kQcWorkerReadinessStoreMaxEnrolledAccounts + 1,
                                        kAccountA)));
        check(tooMany.m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest,
              "超过 16 条登记 -> invalid");

        const QcWorkerReadinessStoreWriteResult duplicate = buildEnrollment(
            meta, enrollmentRequest(kProject, 2, 3, {kAccountA, kAccountA}));
        check(duplicate.m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest,
              "重复账户 -> invalid");

        const QcWorkerReadinessStoreWriteResult zeroGeneration = buildEnrollment(
            meta, enrollmentRequest(kProject, 2, 0, {kAccountA}));
        check(zeroGeneration.m_eStatus ==
                  QcWorkerReadinessStoreStatus::kInvalidRequest,
              "零新代次 -> invalid");

        // disabled 与 enabled 空登记不同；disable 前进代次并删除旧心跳。
        check(applyBuilt(meta, buildHeartbeat(meta,
                                              heartbeatRequest(kAccountA, 2, 10,
                                                               kObservedMs)),
                         "代次 2 心跳"),
              "代次 2 心跳落盘");
        const QcWorkerReadinessStoreWriteResult disable = buildEnrollment(
            meta, enrollmentRequest(kProject, 2, 3, {}, false));
        check(disable.m_eStatus == QcWorkerReadinessStoreStatus::kStored &&
                  disable.m_vWrites.size() == 2,
              "disable：1 条登记 + 1 条旧心跳删除");
        check(applyBuilt(meta, disable, "disable"), "disable 落盘");

        read = readState(meta, kProject);
        check(read.m_eStatus == QcWorkerReadinessStoreStatus::kOk &&
                  !read.m_sEnrollment.m_bEnabled &&
                  read.m_sEnrollment.m_u64Generation == 3 &&
                  read.m_sEnrollment.m_vAccountIds.empty() &&
                  read.m_vHeartbeats.empty(),
              "disabled 登记为空账户且旧心跳清空");

        const QcWorkerReadinessStoreWriteResult disabledHeartbeat =
            buildHeartbeat(meta, heartbeatRequest(kAccountA, 3, 10, kObservedMs));
        check(disabledHeartbeat.m_eStatus ==
                      QcWorkerReadinessStoreStatus::kDisabled &&
                  disabledHeartbeat.m_vWrites.empty(),
              "disabled 项目心跳永不写入");

        const QcWorkerReadinessStoreWriteResult disableReplay = buildEnrollment(
            meta, enrollmentRequest(kProject, 2, 3, {}, false));
        check(disableReplay.m_eStatus == QcWorkerReadinessStoreStatus::kReplayed &&
                  disableReplay.m_vWrites.empty(),
              "disable 完全重放 -> replayed 无写");

        check(buildEnrollment(meta, enrollmentRequest(kProject, 3, 4, {kAccountA},
                                                      false))
                      .m_eStatus == QcWorkerReadinessStoreStatus::kInvalidRequest,
              "disabled 携带账户 -> invalid");

        const QcWorkerReadinessStoreWriteResult enable = buildEnrollment(
            meta, enrollmentRequest(kProject, 3, 4, {kAccountA}, true));
        check(enable.m_eStatus == QcWorkerReadinessStoreStatus::kStored,
              "重新 enable -> stored");
        check(applyBuilt(meta, enable, "重新 enable"), "重新 enable 落盘");

        const QcWorkerReadinessStoreWriteResult enableReplay = buildEnrollment(
            meta, enrollmentRequest(kProject, 3, 4, {kAccountA}, true));
        check(enableReplay.m_eStatus == QcWorkerReadinessStoreStatus::kReplayed &&
                  enableReplay.m_vWrites.empty(),
              "enable 完全重放 -> replayed 无写");

        const QcWorkerReadinessStoreWriteResult enabledEmpty = buildEnrollment(
            meta, enrollmentRequest(kProject, 4, 5, {}, true));
        check(enabledEmpty.m_eStatus == QcWorkerReadinessStoreStatus::kStored,
              "enabled 空登记 -> stored");
        check(applyBuilt(meta, enabledEmpty, "enabled 空登记"),
              "enabled 空登记落盘");
        read = readState(meta, kProject);
        check(read.m_eStatus == QcWorkerReadinessStoreStatus::kOk &&
                  read.m_sEnrollment.m_bEnabled &&
                  read.m_sEnrollment.m_vAccountIds.empty(),
              "enabled 空登记与 disabled 区分");

        const QcWorkerReadinessStoreWriteResult disableAgain = buildEnrollment(
            meta, enrollmentRequest(kProject, 5, 6, {}, false));
        check(disableAgain.m_eStatus == QcWorkerReadinessStoreStatus::kStored,
              "再次 disable -> stored");
        check(applyBuilt(meta, disableAgain, "再次 disable"), "再次 disable 落盘");
        read = readState(meta, kProject);
        check(read.m_eStatus == QcWorkerReadinessStoreStatus::kOk &&
                  !read.m_sEnrollment.m_bEnabled &&
                  read.m_sEnrollment.m_vAccountIds.empty(),
              "再次 disable 后状态明确");

        meta.close();
    }
    resetRoot(pathRoot);
}

void testHeartbeatRules() {
    const std::filesystem::path pathRoot = makeRoot("heartbeat");
    resetRoot(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "unit-qc-store-heartbeat");
        meta.open();
        seedEnrollment(meta, 1, {kAccountA, kAccountB}, "预置登记");

        const QcWorkerReadinessStoreWriteResult first =
            buildHeartbeat(meta, heartbeatRequest(kAccountA, 1, 10, kObservedMs));
        check(first.m_eStatus == QcWorkerReadinessStoreStatus::kStored &&
                  first.m_vWrites.size() == 1,
              "首条心跳：写一条");
        check(applyBuilt(meta, first, "首条心跳"), "首条心跳落盘");

        const QcWorkerReadinessStoreWriteResult replay =
            buildHeartbeat(meta, heartbeatRequest(kAccountA, 1, 10, kObservedMs));
        check(replay.m_eStatus == QcWorkerReadinessStoreStatus::kReplayed &&
                  replay.m_vWrites.empty(),
              "心跳完全重放 -> replayed 无写");

        QcWorkerReadinessHeartbeatWriteRequest conflict =
            heartbeatRequest(kAccountA, 1, 10, kObservedMs);
        conflict.m_strSessionDigest = kDigestB;
        check(buildHeartbeat(meta, conflict).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kConflict,
              "同观测时刻不同内容 -> conflict");

        check(buildHeartbeat(meta, heartbeatRequest(kAccountA, 1, 10,
                                                    kObservedMs + 29'999))
                      .m_eStatus == QcWorkerReadinessStoreStatus::kRefreshTooSoon,
              "间隔 29999ms -> refresh_too_soon");

        check(buildHeartbeat(meta, heartbeatRequest(kAccountA, 1, 10,
                                                    kObservedMs + 30'000))
                      .m_eStatus == QcWorkerReadinessStoreStatus::kStored,
              "间隔恰好 30000ms -> stored");

        check(buildHeartbeat(meta, heartbeatRequest(kAccountA, 1, 10,
                                                    kObservedMs - 1))
                      .m_eStatus == QcWorkerReadinessStoreStatus::kConflict,
              "同任期观测回退 -> conflict");

        check(buildHeartbeat(meta, heartbeatRequest(kAccountA, 2, 10,
                                                    kObservedMs + 40'000))
                      .m_eStatus ==
                  QcWorkerReadinessStoreStatus::kGenerationMismatch,
              "登记代次不符 -> generation_mismatch");

        check(buildHeartbeat(meta, heartbeatRequest(kAccountC, 1, 10,
                                                    kObservedMs + 40'000))
                      .m_eStatus == QcWorkerReadinessStoreStatus::kNotEnrolled,
              "未在册账户 -> not_enrolled");

        QcWorkerReadinessHeartbeatWriteRequest badExpiry =
            heartbeatRequest(kAccountA, 1, 10, kObservedMs + 70'000);
        badExpiry.m_i64CredentialExpiresWallMs = kNowWallMs;
        check(buildHeartbeat(meta, badExpiry).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kInvalidRequest,
              "凭据恰好当前到期 -> invalid");

        QcWorkerReadinessHeartbeatWriteRequest badDigest =
            heartbeatRequest(kAccountA, 1, 10, kObservedMs + 70'000);
        badDigest.m_strSessionDigest = "not-a-digest";
        check(buildHeartbeat(meta, badDigest).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kInvalidRequest,
              "非法会话摘要 -> invalid");

        QcWorkerReadinessHeartbeatWriteRequest badCapabilities =
            heartbeatRequest(kAccountA, 1, 10, kObservedMs + 70'000);
        badCapabilities.m_jsCapabilities = Json{{"blob", std::string(
            kQcWorkerReadinessStoreMaxCapabilityBytes + 1, 'x')}};
        check(buildHeartbeat(meta, badCapabilities).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kInvalidRequest,
              "能力声明超限 -> invalid");

        // 旧任期行允许被当前任期覆盖，且不比较跨主机单调时刻。
        check(applyBuilt(meta, buildHeartbeat(meta,
                                              heartbeatRequest(kAccountB, 1, 9,
                                                               kObservedMs + 1'000)),
                         "旧任期心跳"),
              "旧任期心跳落盘");
        check(buildHeartbeat(meta, heartbeatRequest(kAccountB, 1, 10,
                                                    kObservedMs))
                      .m_eStatus == QcWorkerReadinessStoreStatus::kStored,
              "当前任期低于旧任期 tick 仍可覆盖");

        meta.close();
    }
    resetRoot(pathRoot);
}

void testCrossGenerationAndCorruption() {
    const std::filesystem::path pathRoot = makeRoot("corruption");
    resetRoot(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "unit-qc-store-corruption");
        meta.open();

        check(readState(meta, kProject).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kAbsent,
              "无登记无心跳 -> absent");

        check(applyWrites(meta,
                          {MetaState::rawPut(
                              MetaState::cfMeta(),
                              qcWorkerReadinessHeartbeatKey(kProject, kAccountA),
                              "{}")},
                          "游离心跳落盘"),
              "游离心跳写入");
        check(readState(meta, kProject).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kCorrupt,
              "登记不存在但有心跳 -> corrupt");

        meta.close();
    }
    resetRoot(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "unit-qc-store-corruption-2");
        meta.open();
        seedEnrollment(meta, 1, {kAccountA}, "预置登记");

        check(applyWrites(meta,
                          {MetaState::rawPut(
                              MetaState::cfMeta(),
                              qcWorkerReadinessEnrollmentKey(kProject), "{")},
                          "损坏登记落盘"),
              "损坏登记写入");
        check(readState(meta, kProject).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kCorrupt,
              "损坏登记 -> corrupt（不是 absent）");

        meta.close();
    }
    resetRoot(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "unit-qc-store-corruption-3");
        meta.open();
        seedEnrollment(meta, 1, {kAccountA}, "预置代次 1 登记");
        (void)applyBuilt(meta,
                         buildEnrollment(meta, enrollmentRequest(kProject, 1, 2,
                                                                 {kAccountA})),
                         "提升到代次 2");

        // 直接写一条代次 1 的合法心跳；读取允许旧代次行，写心跳时不比较其 tick。
        QcWorkerReadinessStoredHeartbeat oldGeneration;
        oldGeneration.m_strProjectId = kProject;
        oldGeneration.m_strAccountId = kAccountA;
        oldGeneration.m_u64EnrollmentGeneration = 1;
        oldGeneration.m_u64LeaderTerm = 10;
        oldGeneration.m_i64ObservedMonotonicMs = kObservedMs + 200'000;
        oldGeneration.m_i64CredentialExpiresWallMs = kCredentialExpiresWallMs;
        oldGeneration.m_strSessionDigest = kDigestB;
        oldGeneration.m_jsCapabilities = Json::object();
        const std::string strOld =
            encodeQcWorkerReadinessHeartbeatRecord(oldGeneration);
        check(!strOld.empty(), "旧代次心跳可编码");
        check(applyWrites(meta,
                          {MetaState::rawPut(
                              MetaState::cfMeta(),
                              qcWorkerReadinessHeartbeatKey(kProject, kAccountA),
                              strOld)},
                          "旧代次心跳落盘"),
              "旧代次心跳写入");

        QcWorkerReadinessStoreReadResult read = readState(meta, kProject);
        check(read.m_eStatus == QcWorkerReadinessStoreStatus::kOk &&
                  read.m_vHeartbeats.size() == 1 &&
                  read.m_vHeartbeats[0].m_u64EnrollmentGeneration == 1,
              "读取保留旧代次行供决策过滤");

        check(buildHeartbeat(meta, heartbeatRequest(kAccountA, 2, 10, kObservedMs))
                      .m_eStatus == QcWorkerReadinessStoreStatus::kStored,
              "旧代次高 tick 不阻塞当前代次较低 tick 写入");

        // 键与值账户不符是损坏，不是 absent。
        const std::string strHeartbeat =
            encodeQcWorkerReadinessHeartbeatRecord(
                QcWorkerReadinessStoredHeartbeat{
                    kProject, kAccountA, 2, 10, kObservedMs,
                    kCredentialExpiresWallMs, kDigestA, Json::object()});
        check(!strHeartbeat.empty(), "当前心跳可编码");
        check(applyWrites(meta,
                          {MetaState::rawPut(
                              MetaState::cfMeta(),
                              qcWorkerReadinessHeartbeatKey(kProject, kAccountB),
                              strHeartbeat)},
                          "键值账户错位落盘"),
              "键值账户错位写入");
        check(readState(meta, kProject).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kCorrupt,
              "键值账户错位 -> corrupt");

        meta.close();
    }
    resetRoot(pathRoot);
}

void testReadBounds() {
    const std::filesystem::path pathRoot = makeRoot("bounds");
    resetRoot(pathRoot);
    {
        MetaState meta(makeConfig(pathRoot), "unit-qc-store-bounds");
        meta.open();
        std::vector<std::string> vAccounts;
        for (std::size_t nIndex = 0;
             nIndex < kQcWorkerReadinessStoreMaxEnrolledAccounts; ++nIndex) {
            vAccounts.push_back("account-" + std::to_string(nIndex));
        }
        seedEnrollment(meta, 1, vAccounts, "预置 16 账户");

        std::vector<MetaState::RawWrite> vWrites;
        for (const std::string &strAccount : vAccounts) {
            const QcWorkerReadinessStoredHeartbeat heartbeat{
                kProject, strAccount, 1, 10, kObservedMs,
                kCredentialExpiresWallMs, kDigestA, Json::object()};
            vWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(),
                qcWorkerReadinessHeartbeatKey(kProject, strAccount),
                encodeQcWorkerReadinessHeartbeatRecord(heartbeat)));
        }
        check(applyWrites(meta, vWrites, "预置 16 条心跳"), "16 条心跳写入");
        check(readState(meta, kProject).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kOk,
              "恰好 16 条心跳可读");

        const QcWorkerReadinessStoredHeartbeat extra{
            kProject, "account-extra", 1, 10, kObservedMs,
            kCredentialExpiresWallMs, kDigestA, Json::object()};
        check(applyWrites(meta,
                          {MetaState::rawPut(
                              MetaState::cfMeta(),
                              qcWorkerReadinessHeartbeatKey(kProject,
                                                            "account-extra"),
                              encodeQcWorkerReadinessHeartbeatRecord(extra))},
                          "第 17 条心跳落盘"),
              "第 17 条心跳写入");
        check(readState(meta, kProject).m_eStatus ==
                  QcWorkerReadinessStoreStatus::kCorrupt,
              "超过 16 条心跳 -> corrupt（有界扫描）");

        meta.close();
    }
    resetRoot(pathRoot);
}

void testSerializer() {
    const QcWorkerReadinessStoredEnrollment enrollment{
        kProject, true, 3, {kAccountA, kAccountB}};
    const std::string strEnrollment =
        encodeQcWorkerReadinessEnrollmentRecord(enrollment);
    check(!strEnrollment.empty(), "登记可编码");
    QcWorkerReadinessStoredEnrollment parsedEnrollment;
    std::string strMessage;
    check(parseQcWorkerReadinessEnrollmentRecord(
              strEnrollment, kProject, parsedEnrollment, strMessage) &&
              parsedEnrollment == enrollment,
          "登记编码往返");
    check(!parseQcWorkerReadinessEnrollmentRecord(
              strEnrollment, kOtherProject, parsedEnrollment, strMessage),
          "登记项目不符拒绝");
    check(strEnrollment.find("token") == std::string::npos,
          "登记正文不含 token");

    const QcWorkerReadinessStoredHeartbeat heartbeat{
        kProject, kAccountA, 3, 10, kObservedMs, kCredentialExpiresWallMs,
        kDigestA, Json{{"modes", Json::array({"annotated_multimodal_v1"})}}};
    const std::string strHeartbeat =
        encodeQcWorkerReadinessHeartbeatRecord(heartbeat);
    check(!strHeartbeat.empty(), "心跳可编码");
    QcWorkerReadinessStoredHeartbeat parsedHeartbeat;
    check(parseQcWorkerReadinessHeartbeatRecord(
              strHeartbeat, kProject, kAccountA, parsedHeartbeat, strMessage) &&
              parsedHeartbeat == heartbeat,
          "心跳编码往返");
    check(!parseQcWorkerReadinessHeartbeatRecord(
              strHeartbeat, kProject, kAccountB, parsedHeartbeat, strMessage),
          "心跳账户不符拒绝");
    check(strHeartbeat.find("token") == std::string::npos,
          "心跳正文不含 token");

    QcWorkerReadinessStoredEnrollment duplicate =
        enrollment;
    duplicate.m_vAccountIds = {kAccountA, kAccountA};
    check(encodeQcWorkerReadinessEnrollmentRecord(duplicate).empty(),
          "重复账户编码拒绝");

    QcWorkerReadinessStoredEnrollment disabled = enrollment;
    disabled.m_bEnabled = false;
    disabled.m_vAccountIds.clear();
    check(!encodeQcWorkerReadinessEnrollmentRecord(disabled).empty(),
          "disabled 空账户可编码");
    disabled.m_vAccountIds = {kAccountA};
    check(encodeQcWorkerReadinessEnrollmentRecord(disabled).empty(),
          "disabled 携带账户编码拒绝");

    check(std::string(qcWorkerReadinessStoreStatusCode(
              QcWorkerReadinessStoreStatus::kRefreshTooSoon)) ==
              "refresh_too_soon",
          "稳定状态码");
    check(std::string(qcWorkerReadinessStoreStatusCode(
              QcWorkerReadinessStoreStatus::kDisabled)) == "disabled",
          "disabled 状态码");
}

}  // namespace

int main() {
    testSerializer();
    testEnrollmentLifecycle();
    testHeartbeatRules();
    testCrossGenerationAndCorruption();
    testReadBounds();

    std::cout << "QC Worker 就绪存储：" << g_nChecks << " 项检查，失败 "
              << g_nFailures << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
