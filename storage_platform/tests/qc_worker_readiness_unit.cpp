/**
 * @file qc_worker_readiness_unit.cpp
 * @brief QC Worker 就绪纯决策核心的确定性单测。
 *
 * 覆盖：未 opt-in/暂停/非法/不匹配配置、90s 报告有效期与凭据到期边界、旧登记代次、
 * 撤销/未授权确定排除与认证未知、能力非匹配/未知、每账户单条心跳、换主保护与 TTL
 * 边界、旧任期高 tick 不污染新任期、有界登记及未解析时钟。不启动引擎、不读存储/
 * 网络/真实时钟。
 */

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "engine/qc_worker_readiness.h"

namespace {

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

constexpr std::int64_t kNowMonotonicMs = 10'000'000;
constexpr std::int64_t kNowWallMs = 1'800'000'000'000;
const std::string kProject = "project-a";
const std::string kAccountA = "account-a";
const std::string kAccountB = "account-b";

QcWorkerReadinessEnrolledAccount account(const std::string &strAccountId) {
    QcWorkerReadinessEnrolledAccount out;
    out.m_strAccountId = strAccountId;
    return out;
}

void setHeartbeat(QcWorkerReadinessInput &input, std::size_t nAccount,
                  const QcWorkerReadinessHeartbeat &heartbeat) {
    input.m_enrollment.m_vAccounts[nAccount].m_bHasHeartbeat = true;
    input.m_enrollment.m_vAccounts[nAccount].m_sHeartbeat = heartbeat;
}

QcWorkerReadinessHeartbeat heartbeat(std::int64_t i64ObservedMonotonicMs) {
    QcWorkerReadinessHeartbeat out;
    out.m_u64EnrollmentGeneration = 7;
    out.m_u64LeaderTerm = 10;
    out.m_i64ObservedMonotonicMs = i64ObservedMonotonicMs;
    out.m_bCredentialExpiryResolved = true;
    out.m_i64CredentialExpiresWallMs = kNowWallMs + 1'000'000;
    out.m_eAuth = QcWorkerReadinessAuthState::kValid;
    out.m_eCapability = QcWorkerReadinessCapability::kCompatible;
    return out;
}

QcWorkerReadinessInput baseInput() {
    QcWorkerReadinessInput input;
    input.m_eConfig = QcWorkerReadinessConfigState::kActive;
    input.m_enrollment.m_strProjectId = kProject;
    input.m_enrollment.m_u64Generation = 7;
    input.m_enrollment.m_vAccounts = {account(kAccountA), account(kAccountB)};
    input.m_u64LeaderTerm = 10;
    input.m_i64NowMonotonicMs = kNowMonotonicMs;
    input.m_i64NowWallMs = kNowWallMs;
    input.m_i64CurrentTermStartedMonotonicMs = kNowMonotonicMs - 1'000'000;
    return input;
}

QcWorkerReadinessInput singleAccountInput(const std::string &strAccountId = kAccountA) {
    QcWorkerReadinessInput input = baseInput();
    input.m_enrollment.m_vAccounts = {account(strAccountId)};
    return input;
}

void expectKnown(const QcWorkerReadinessInput &input, std::size_t nExpected,
                 const std::string &strWhat) {
    const QcWorkerReadinessDecision decision = evaluateQcWorkerReadiness(input);
    check(decision.m_bKnown, strWhat + "：known");
    check(decision.m_optCompatibleWorkers.has_value(),
          strWhat + "：计数有值");
    check(decision.m_optCompatibleWorkers.value_or(9999) == nExpected,
          strWhat + "：计数=" + std::to_string(nExpected));
    check(decision.m_strReason.empty(), strWhat + "：已知时原因为空");
}

void expectUnknown(const QcWorkerReadinessInput &input, const char *szReason,
                   const std::string &strWhat) {
    const QcWorkerReadinessDecision decision = evaluateQcWorkerReadiness(input);
    check(!decision.m_bKnown, strWhat + "：unknown");
    check(!decision.m_optCompatibleWorkers.has_value(),
          strWhat + "：未知时计数为 null");
    check(decision.m_strReason == szReason, strWhat + "：原因=" + szReason);
}

void testDisabledAndConfigStates() {
    QcWorkerReadinessInput input = singleAccountInput();
    input.m_eConfig = QcWorkerReadinessConfigState::kDisabled;
    expectUnknown(input, kQcWorkerReadinessReasonDisabled, "未 opt-in");

    input = singleAccountInput();
    input.m_eConfig = QcWorkerReadinessConfigState::kPaused;
    expectUnknown(input, kQcWorkerReadinessReasonPaused, "提交暂停");

    input = singleAccountInput();
    input.m_eConfig = QcWorkerReadinessConfigState::kInvalid;
    expectUnknown(input, kQcWorkerReadinessReasonConfigInvalid, "配置非法");

    input = singleAccountInput();
    input.m_eConfig = QcWorkerReadinessConfigState::kMismatch;
    expectUnknown(input, kQcWorkerReadinessReasonConfigMismatch, "配置不匹配");

    input = singleAccountInput();
    expectKnown(input, 0, "有效登记无心跳时为已知 0");
}

void testHeartbeatExpiry() {
    QcWorkerReadinessInput input = singleAccountInput();
    setHeartbeat(input, 0, heartbeat(kNowMonotonicMs - kQcWorkerReadinessReportTtlMs));
    expectKnown(input, 0, "心跳恰好 90s 到期");

    input = singleAccountInput();
    setHeartbeat(input, 0,
                 heartbeat(kNowMonotonicMs - kQcWorkerReadinessReportTtlMs + 1));
    expectKnown(input, 1, "心跳差 1ms 未到期");

    input = singleAccountInput();
    QcWorkerReadinessHeartbeat expiring = heartbeat(kNowMonotonicMs - 1000);
    expiring.m_i64CredentialExpiresWallMs = kNowWallMs;
    setHeartbeat(input, 0, expiring);
    expectKnown(input, 0, "凭据恰好到期");

    input = singleAccountInput();
    expiring = heartbeat(kNowMonotonicMs - 1000);
    expiring.m_i64CredentialExpiresWallMs = kNowWallMs - 1;
    setHeartbeat(input, 0, expiring);
    expectKnown(input, 0, "凭据已到期");

    input = singleAccountInput();
    expiring = heartbeat(kNowMonotonicMs - 1000);
    expiring.m_i64CredentialExpiresWallMs = kNowWallMs + 1;
    setHeartbeat(input, 0, expiring);
    expectKnown(input, 1, "凭据到期晚 1ms");

    input = singleAccountInput();
    expiring = heartbeat(kNowMonotonicMs - 1000);
    expiring.m_bCredentialExpiryResolved = false;
    setHeartbeat(input, 0, expiring);
    expectUnknown(input, kQcWorkerReadinessReasonStateUnresolved,
                  "TTL 内凭据到期未解析");

    input = singleAccountInput();
    expiring = heartbeat(kNowMonotonicMs - kQcWorkerReadinessReportTtlMs);
    expiring.m_bCredentialExpiryResolved = false;
    setHeartbeat(input, 0, expiring);
    expectKnown(input, 0, "TTL 已到期的心跳不再依赖凭据到期");

    input = singleAccountInput();
    input.m_i64NowWallMs = 0;
    setHeartbeat(input, 0, heartbeat(kNowMonotonicMs - 1000));
    expectUnknown(input, kQcWorkerReadinessReasonClockUnresolved,
                  "可计数心跳缺 wall-clock");
}

void testWrongEnrollmentGeneration() {
    QcWorkerReadinessInput input = singleAccountInput();
    QcWorkerReadinessHeartbeat stale = heartbeat(kNowMonotonicMs - 1000);
    stale.m_u64EnrollmentGeneration = 6;
    setHeartbeat(input, 0, stale);
    expectKnown(input, 0, "旧登记代次不计数");

    input = singleAccountInput();
    stale = heartbeat(kNowMonotonicMs - 1000);
    stale.m_u64EnrollmentGeneration = 0;
    setHeartbeat(input, 0, stale);
    expectKnown(input, 0, "未知登记代次不计数");

    input = singleAccountInput();
    stale = heartbeat(kNowMonotonicMs + 10'000'000'000);
    stale.m_u64EnrollmentGeneration = 6;
    setHeartbeat(input, 0, stale);
    expectKnown(input, 0, "旧代次高 tick 不进入单调比较");

    input = singleAccountInput();
    setHeartbeat(input, 0, heartbeat(kNowMonotonicMs - 1000));
    expectKnown(input, 1, "当前登记代次计数");
}

void testAuthExclusionAndUnknown() {
    QcWorkerReadinessInput input = singleAccountInput();
    QcWorkerReadinessHeartbeat revoked = heartbeat(kNowMonotonicMs - 1000);
    revoked.m_eAuth = QcWorkerReadinessAuthState::kRevoked;
    setHeartbeat(input, 0, revoked);
    expectKnown(input, 0, "已知撤销确定排除");

    input = singleAccountInput();
    QcWorkerReadinessHeartbeat notGranted = heartbeat(kNowMonotonicMs - 1000);
    notGranted.m_eAuth = QcWorkerReadinessAuthState::kNotGranted;
    setHeartbeat(input, 0, notGranted);
    expectKnown(input, 0, "已知未授权确定排除");

    input = singleAccountInput();
    QcWorkerReadinessHeartbeat authUnknown = heartbeat(kNowMonotonicMs - 1000);
    authUnknown.m_eAuth = QcWorkerReadinessAuthState::kUnknown;
    setHeartbeat(input, 0, authUnknown);
    expectUnknown(input, kQcWorkerReadinessReasonAuthUnresolved, "认证未知仍未知");

    input = singleAccountInput();
    revoked = heartbeat(kNowMonotonicMs - 1000);
    revoked.m_eAuth = QcWorkerReadinessAuthState::kRevoked;
    revoked.m_bCredentialExpiryResolved = false;
    setHeartbeat(input, 0, revoked);
    expectKnown(input, 0, "撤销排除不依赖凭据到期解析");

    input = baseInput();
    revoked = heartbeat(kNowMonotonicMs - 1000);
    revoked.m_eAuth = QcWorkerReadinessAuthState::kRevoked;
    setHeartbeat(input, 0, revoked);
    setHeartbeat(input, 1, heartbeat(kNowMonotonicMs - 1000));
    expectKnown(input, 1, "单账户撤销不使整体未知");

    input = singleAccountInput();
    revoked = heartbeat(kNowMonotonicMs - kQcWorkerReadinessReportTtlMs);
    revoked.m_eAuth = QcWorkerReadinessAuthState::kRevoked;
    setHeartbeat(input, 0, revoked);
    expectKnown(input, 0, "已过期心跳不因撤销改变已知结果");
}

void testCapabilityMatch() {
    QcWorkerReadinessInput input = singleAccountInput();
    QcWorkerReadinessHeartbeat incompatible = heartbeat(kNowMonotonicMs - 1000);
    incompatible.m_eCapability = QcWorkerReadinessCapability::kIncompatible;
    setHeartbeat(input, 0, incompatible);
    expectKnown(input, 0, "有效非兼容声明按已知非匹配");

    input = singleAccountInput();
    QcWorkerReadinessHeartbeat capUnknown = heartbeat(kNowMonotonicMs - 1000);
    capUnknown.m_eCapability = QcWorkerReadinessCapability::kUnknown;
    setHeartbeat(input, 0, capUnknown);
    expectUnknown(input, kQcWorkerReadinessReasonCapabilityUnresolved, "能力未知仍未知");

    input = singleAccountInput();
    incompatible = heartbeat(kNowMonotonicMs - 1000);
    incompatible.m_eCapability = QcWorkerReadinessCapability::kIncompatible;
    incompatible.m_bCredentialExpiryResolved = false;
    setHeartbeat(input, 0, incompatible);
    expectKnown(input, 0, "非兼容排除不依赖凭据到期解析");

    input = baseInput();
    incompatible = heartbeat(kNowMonotonicMs - 1000);
    incompatible.m_eCapability = QcWorkerReadinessCapability::kIncompatible;
    setHeartbeat(input, 0, incompatible);
    setHeartbeat(input, 1, heartbeat(kNowMonotonicMs - 1000));
    expectKnown(input, 1, "单账户非兼容不使整体未知");
}

void testOneHeartbeatPerAccount() {
    QcWorkerReadinessInput input = baseInput();
    setHeartbeat(input, 0, heartbeat(kNowMonotonicMs - 1000));
    setHeartbeat(input, 1, heartbeat(kNowMonotonicMs - 1000));
    expectKnown(input, 2, "两个在册账户各一条心跳");

    input = singleAccountInput();
    setHeartbeat(input, 0, heartbeat(kNowMonotonicMs - 1000));
    expectKnown(input, 1, "单账户单条心跳只计一次");

    input = baseInput();
    input.m_enrollment.m_vAccounts.push_back(account(kAccountA));
    expectUnknown(input, kQcWorkerReadinessReasonEnrollmentInvalid, "重复账户登记未知");
}

void testTermTransition() {
    QcWorkerReadinessInput input = singleAccountInput();
    input.m_i64CurrentTermStartedMonotonicMs = kNowMonotonicMs - 1000;
    QcWorkerReadinessHeartbeat old = heartbeat(kNowMonotonicMs - 2000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    expectUnknown(input, kQcWorkerReadinessReasonTermTransition,
                  "换主后旧心跳未重观测");

    // 旧任期的 tick 来自另一台主机；即使远大于当前 now 也不能判为时钟错误。
    input = singleAccountInput();
    input.m_i64CurrentTermStartedMonotonicMs = kNowMonotonicMs - 1000;
    old = heartbeat(kNowMonotonicMs + 10'000'000'000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    expectUnknown(input, kQcWorkerReadinessReasonTermTransition,
                  "旧任期高 tick 不污染为新任期时钟未知");

    input = singleAccountInput();
    input.m_i64CurrentTermStartedMonotonicMs =
        kNowMonotonicMs - kQcWorkerReadinessReportTtlMs;
    old = heartbeat(kNowMonotonicMs + 10'000'000'000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    expectKnown(input, 0, "旧任期高 tick 在 TTL 后不永久毒化");

    input = singleAccountInput();
    input.m_i64CurrentTermStartedMonotonicMs =
        kNowMonotonicMs - kQcWorkerReadinessReportTtlMs + 1;
    old = heartbeat(kNowMonotonicMs + 10'000'000'000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    expectUnknown(input, kQcWorkerReadinessReasonTermTransition,
                  "换主 TTL 差 1ms 仍未知");

    input = singleAccountInput();
    input.m_i64CurrentTermStartedMonotonicMs = kNowMonotonicMs - 1000;
    old = heartbeat(kNowMonotonicMs - 2000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    setHeartbeat(input, 0, heartbeat(kNowMonotonicMs - 500));
    expectKnown(input, 1, "当前任期重新观测后立即恢复");

    input = baseInput();
    input.m_i64CurrentTermStartedMonotonicMs = kNowMonotonicMs - 1000;
    old = heartbeat(kNowMonotonicMs + 10'000'000'000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    setHeartbeat(input, 1, heartbeat(kNowMonotonicMs - 500));
    expectUnknown(input, kQcWorkerReadinessReasonTermTransition,
                  "仍有账户保留旧任期证据则保持未知");

    input = baseInput();
    input.m_i64CurrentTermStartedMonotonicMs =
        kNowMonotonicMs - kQcWorkerReadinessReportTtlMs;
    old = heartbeat(kNowMonotonicMs + 10'000'000'000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    setHeartbeat(input, 1, heartbeat(kNowMonotonicMs - 500));
    expectKnown(input, 1, "换主 TTL 后旧任期证据不计数");

    input = singleAccountInput();
    input.m_i64CurrentTermStartedMonotonicMs = kNowMonotonicMs - 1000;
    QcWorkerReadinessHeartbeat futureTerm = heartbeat(kNowMonotonicMs - 1000);
    futureTerm.m_u64LeaderTerm = 11;
    setHeartbeat(input, 0, futureTerm);
    expectUnknown(input, kQcWorkerReadinessReasonStateUnresolved, "未来任期未知");

    input = singleAccountInput();
    old = heartbeat(kNowMonotonicMs + 10'000'000'000);
    old.m_u64LeaderTerm = 9;
    old.m_u64EnrollmentGeneration = 6;
    setHeartbeat(input, 0, old);
    expectKnown(input, 0, "旧代次旧任期不触发换主保护");
}

void testEnrollmentBounds() {
    QcWorkerReadinessInput input = baseInput();
    input.m_enrollment.m_vAccounts.clear();
    for (std::size_t nIndex = 0;
         nIndex <= kQcWorkerReadinessMaxEnrolledAccounts; ++nIndex) {
        input.m_enrollment.m_vAccounts.push_back(
            account("account-" + std::to_string(nIndex)));
    }
    expectUnknown(input, kQcWorkerReadinessReasonEnrollmentInvalid, "超过 16 个账户未知");

    input = baseInput();
    input.m_enrollment.m_u64Generation = 0;
    expectUnknown(input, kQcWorkerReadinessReasonEnrollmentInvalid, "零登记代次未知");

    input = baseInput();
    input.m_enrollment.m_strProjectId.clear();
    expectUnknown(input, kQcWorkerReadinessReasonEnrollmentInvalid, "缺项目登记未知");

    input = baseInput();
    input.m_enrollment.m_vAccounts.clear();
    for (std::size_t nIndex = 0; nIndex < kQcWorkerReadinessMaxEnrolledAccounts;
         ++nIndex) {
        input.m_enrollment.m_vAccounts.push_back(
            account("account-" + std::to_string(nIndex)));
        setHeartbeat(input, nIndex, heartbeat(kNowMonotonicMs - 1000));
    }
    expectKnown(input, kQcWorkerReadinessMaxEnrolledAccounts, "16 个账户全部计数");

    input = baseInput();
    input.m_enrollment.m_vAccounts.clear();
    expectKnown(input, 0, "空登记为已知 0");
}

void testClockAndStateUnresolved() {
    QcWorkerReadinessInput input = singleAccountInput();
    input.m_i64NowMonotonicMs = 0;
    expectUnknown(input, kQcWorkerReadinessReasonClockUnresolved, "单调时钟缺失");

    input = singleAccountInput();
    input.m_u64LeaderTerm = 0;
    expectUnknown(input, kQcWorkerReadinessReasonLeaderUnresolved, "Leader 任期缺失");

    input = singleAccountInput();
    setHeartbeat(input, 0, heartbeat(kNowMonotonicMs + 1));
    expectUnknown(input, kQcWorkerReadinessReasonClockUnresolved, "当前任期心跳在未来");

    input = singleAccountInput();
    setHeartbeat(input, 0, heartbeat(0));
    expectUnknown(input, kQcWorkerReadinessReasonClockUnresolved, "当前任期心跳时刻缺失");

    input = singleAccountInput();
    QcWorkerReadinessHeartbeat old = heartbeat(kNowMonotonicMs - 2000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    input.m_i64CurrentTermStartedMonotonicMs = 0;
    expectUnknown(input, kQcWorkerReadinessReasonClockUnresolved,
                  "换主保护缺任期起点");

    input = singleAccountInput();
    old = heartbeat(kNowMonotonicMs - 2000);
    old.m_u64LeaderTerm = 9;
    setHeartbeat(input, 0, old);
    input.m_i64CurrentTermStartedMonotonicMs = kNowMonotonicMs + 1;
    expectUnknown(input, kQcWorkerReadinessReasonClockUnresolved,
                  "任期起点晚于当前时钟");
}

}  // namespace

int main() {
    testDisabledAndConfigStates();
    testHeartbeatExpiry();
    testWrongEnrollmentGeneration();
    testAuthExclusionAndUnknown();
    testCapabilityMatch();
    testOneHeartbeatPerAccount();
    testTermTransition();
    testEnrollmentBounds();
    testClockAndStateUnresolved();

    std::cout << "QC Worker 就绪决策：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
