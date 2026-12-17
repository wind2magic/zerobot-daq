/**
 * @file engine_ai_task_unit.cpp
 * @brief AI 辅助审核/标注任务持久化原语的窄单测（内存存储缝，无引擎/网络/时钟）。
 *
 * 覆盖：创建 pin/task/window/history 原子落盘与重放、60 秒窗口边界、source/QC target
 * 分离或同键合并 pin、存储失败不留半写、项目隔离、单次 begin-call 预算与重放不再授权、
 * 旧 attempt/过期 lease/错 owner 拒绝、成功结果与结果 pin 原子落盘、终态历史与 pin 保留。
 * 末尾用真实 MetaState（临时 RocksDB）验证 close/reopen 后的 task、call marker 与 QC pin；
 * `failNextBatchForTest` 只证明调用底层 DB 前的 prewrite 失败，不模拟真实 EIO。
 */

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "common/config.h"
#include "engine/ai_task_store.h"
#include "engine/keycodec.h"

namespace {

using sp::engine::MetaState;
using sp::Json;
using sp::parseJsonStrict;
using sp::dumpJson;
using sp::canonicalJson;
using namespace sp::engine::ai;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

std::string hexText(char cChar, std::size_t nLength) {
    return std::string(nLength, cChar);
}

std::string idOf(char cChar) {
    const unsigned int nValue = static_cast<unsigned char>(cChar);
    const std::string strPair{
        "0123456789abcdef"[(nValue >> 4) & 0xFu],
        "0123456789abcdef"[nValue & 0xFu]};
    std::string strOut;
    while (strOut.size() < 32) strOut += strPair;
    return strOut;
}
std::string digestOf(char cChar) { return hexText(cChar, 64); }

/** @brief 内存存储缝：整批失败时一个键也不改，模拟 applyBatch 的原子语义。 */
class FakeIo final : public AiTaskStoreIo {
public:
    std::map<std::string, std::string> m_values;
    std::vector<MetaState::RawWrite> m_vLastBatch;
    bool m_bFailNextBatch = false;
    bool m_bFailNextScan = false;

    AiTaskStoreRead read(const std::string &strKey) override {
        AiTaskStoreRead result;
        result.m_bOk = true;
        const auto iter = m_values.find(strKey);
        result.m_bFound = iter != m_values.end();
        if (result.m_bFound) result.m_strValue = iter->second;
        return result;
    }

    bool writeBatch(const std::vector<MetaState::RawWrite> &vWrites) override {
        m_vLastBatch.clear();
        if (m_bFailNextBatch) {
            m_bFailNextBatch = false;
            return false;
        }
        for (const MetaState::RawWrite &write : vWrites) {
            if (write.m_strCf != MetaState::cfMeta()) return false;
        }
        m_vLastBatch = vWrites;
        for (const MetaState::RawWrite &write : vWrites) {
            if (write.m_bDelete) {
                m_values.erase(write.m_strKey);
            } else {
                m_values[write.m_strKey] = write.m_strValue;
            }
        }
        return true;
    }

    AiTaskStoreScanPage scanPrefixFrom(const std::string &strPrefix,
                                       const std::string &strAfterKey,
                                       std::size_t nMaxEntries,
                                       std::uint64_t u64MaxBytes,
                                       bool bStrictByteBound) override {
        AiTaskStoreScanPage page;
        if (m_bFailNextScan) {
            m_bFailNextScan = false;
            return page;
        }
        if (nMaxEntries == 0 || u64MaxBytes == 0) {
            page.m_bTruncated = true;
            page.m_bOk = true;
            if (bStrictByteBound && u64MaxBytes == 0) {
                page.m_bTruncated = false;
                page.m_bOk = false;
                page.m_bOversizedFirst = true;
            }
            return page;
        }
        page.m_bOk = true;
        std::uint64_t u64Bytes = 0;
        std::size_t nCount = 0;
        for (auto iter = m_values.lower_bound(strPrefix); iter != m_values.end(); ++iter) {
            if (iter->first.rfind(strPrefix, 0) != 0) break;
            if (!strAfterKey.empty() && iter->first <= strAfterKey) continue;
            const std::uint64_t u64EntryBytes = static_cast<std::uint64_t>(
                iter->first.size() + iter->second.size());
            if (nCount >= nMaxEntries) {
                page.m_bTruncated = true;
                break;
            }
            if (bStrictByteBound && u64EntryBytes > u64MaxBytes) {
                if (nCount == 0) {
                    page.m_bOk = false;
                    page.m_bOversizedFirst = true;
                    page.m_bTruncated = false;
                    page.m_u64BytesRead = 0;
                    return page;
                }
                page.m_bTruncated = true;
                break;
            }
            if (nCount != 0 &&
                (u64Bytes > u64MaxBytes ||
                 u64EntryBytes > u64MaxBytes - u64Bytes)) {
                page.m_bTruncated = true;
                break;
            }
            page.m_vEntries.push_back(
                AiTaskStoreScanEntry{iter->first, iter->second});
            u64Bytes += u64EntryBytes;
            ++nCount;
        }
        page.m_u64BytesRead = u64Bytes;
        return page;
    }
};

AiTaskCreateCommand makeCreate(const std::string &strProjectId, char cTask,
                               char cEpisode) {
    AiTaskCreateCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = idOf(cTask);
    command.m_strEpisodeId = std::string(1, cEpisode);
    command.m_u64EpisodeDurationUs = 10000000;
    command.m_u64StartUs = 1000000;
    command.m_u64EndUs = 2000000;
    command.m_strWindowId =
        aiWindowId(command.m_strTaskId, command.m_strEpisodeId, command.m_u64StartUs,
                   command.m_u64EndUs);
    command.m_strCreatedBy = "creator-1";
    command.m_i64CreatedAtMs = 1000;
    command.m_eKind = AiTaskKind::kAnnotationCandidate;
    command.m_source = AiSourceRef{"pkg-1", 3, digestOf('b')};
    command.m_strInputManifestDigest = digestOf('c');
    command.m_strPreviewPackageId = "pkg-preview";
    command.m_u64PreviewVersion = 2;
    command.m_strPreviewManifestDigest = digestOf('d');
    command.m_target.m_eKind = AiTaskKind::kAnnotationCandidate;
    command.m_target.m_annotation.m_u64LabelRevision = 4;
    command.m_strModelProfileId = "profile-1";
    command.m_u64ModelProfileRevision = 2;
    command.m_strPromptId = "prompt-1";
    command.m_u64PromptRevision = 3;
    command.m_strServiceConfigDigest = digestOf('1');
    command.m_strRequestParametersDigest = digestOf('2');
    command.m_strConsentDigest = digestOf('3');
    return command;
}

void configureQcTarget(AiTaskCreateCommand &command, const std::string &strQcPackageId,
                       std::uint64_t u64QcVersion) {
    command.m_eKind = AiTaskKind::kQcAdvisory;
    command.m_target = AiTargetCommand{};
    command.m_target.m_eKind = AiTaskKind::kQcAdvisory;
    command.m_target.m_quality.m_strSubmissionId = idOf('9');
    command.m_target.m_quality.m_strAnnotationDigest = digestOf('a');
    command.m_target.m_quality.m_u64Round = 2;
    command.m_target.m_quality.m_qcRef =
        AiQcRef{strQcPackageId, u64QcVersion, digestOf('b'), digestOf('a'), "rules-1"};
}

std::size_t countPinWrites(const FakeIo &io) {
    std::size_t nCount = 0;
    for (const MetaState::RawWrite &write : io.m_vLastBatch) {
        if (write.m_strKey.rfind("ai/pin/", 0) == 0) ++nCount;
    }
    return nCount;
}

sp::Config makeMetaConfig(const std::filesystem::path &pathRoot) {
    sp::Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

AiTaskClaimCommand makeClaim(const std::string &strProjectId, char cTask,
                             std::int64_t i64NowMs = 1000,
                             std::int64_t i64ExpiresMs = 601000) {
    AiTaskClaimCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = idOf(cTask);
    command.m_strOwnerUserId = "worker-1";
    command.m_u64ExpectedAttempt = 0;
    command.m_strLeaseDigest = digestOf('d');
    command.m_i64LeaseExpiresMs = i64ExpiresMs;
    command.m_i64NowMs = i64NowMs;
    return command;
}

AiWindowCallCommand makeCall(const std::string &strProjectId, char cTask,
                             const std::string &strWindowId, char cCallKey,
                             std::int64_t i64NowMs = 2000) {
    AiWindowCallCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = idOf(cTask);
    command.m_strWindowId = strWindowId;
    command.m_strOwnerUserId = "worker-1";
    command.m_u64Attempt = 1;
    command.m_strLeaseDigest = digestOf('d');
    command.m_strCallKey = idOf(cCallKey);
    command.m_strRequestDigest = digestOf('e');
    command.m_i64NowMs = i64NowMs;
    return command;
}

AiWindowResultCommand makeResult(const std::string &strProjectId, char cTask,
                                 const std::string &strWindowId, char cCallKey,
                                 AiWindowOutcome eOutcome = AiWindowOutcome::kSucceeded) {
    AiWindowResultCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = idOf(cTask);
    command.m_strWindowId = strWindowId;
    command.m_strOwnerUserId = "worker-1";
    command.m_u64Attempt = 1;
    command.m_strLeaseDigest = digestOf('d');
    command.m_strCallKey = idOf(cCallKey);
    command.m_i64NowMs = 3000;
    command.m_eOutcome = eOutcome;
    if (eOutcome == AiWindowOutcome::kSucceeded) {
        command.m_optResult =
            AiResultRef{"result-pkg", 2, digestOf('4'), digestOf('5')};
    } else {
        command.m_strErrorCode = "ai_invalid_result";
    }
    return command;
}

AiTaskFinalizeCommand makeFinalize(const std::string &strProjectId, char cTask,
                                   AiTaskOutcome eOutcome = AiTaskOutcome::kSucceeded) {
    AiTaskFinalizeCommand command;
    command.m_strProjectId = strProjectId;
    command.m_strTaskId = idOf(cTask);
    command.m_strOwnerUserId = "worker-1";
    command.m_u64Attempt = 1;
    command.m_strLeaseDigest = digestOf('d');
    command.m_i64NowMs = 4000;
    command.m_eOutcome = eOutcome;
    return command;
}

void driveToRunning(FakeIo &io, const std::string &strProjectId,
                    const AiTaskCreateCommand &create) {
    const AiTaskCreateResult created = createAiTask(io, create);
    check(created.m_eStatus == AiStoreStatus::kApplied, "前置：创建成功");
    AiTaskClaimCommand claim = makeClaim(strProjectId, 'a');
    claim.m_strTaskId = create.m_strTaskId;
    const AiTaskClaimResult claimed = claimAiTask(io, claim);
    check(claimed.m_eStatus == AiStoreStatus::kApplied, "前置：领取成功");
}

void driveToCall(FakeIo &io, const std::string &strProjectId,
                 const AiTaskCreateCommand &create, char cCallKey) {
    driveToRunning(io, strProjectId, create);
    AiWindowCallCommand call = makeCall(strProjectId, 'a', create.m_strWindowId, cCallKey);
    call.m_strTaskId = create.m_strTaskId;
    const AiWindowCallResult called = beginAiWindowCall(io, call);
    check(called.m_eStatus == AiStoreStatus::kApplied && called.m_bAuthorized,
          "前置：begin-call 授权");
}

void testHelpers() {
    check(isAiStoreId(idOf('a')), "32 位小写十六进制 ID 合法");
    check(!isAiStoreId(hexText('A', 32)), "大写 ID 非法");
    check(isAiStoreDigest(digestOf('a')), "64 位小写十六进制摘要合法");
    check(!isAiStoreDigest(hexText('a', 63)), "短摘要非法");

    const std::string strWindowA = aiWindowId(idOf('a'), "0", 1, 2);
    const std::string strWindowB = aiWindowId(idOf('a'), "0", 1, 2);
    check(strWindowA == strWindowB && strWindowA.size() == 32, "窗口 ID 确定性");
    check(aiWindowId(idOf('a'), "0", 1, 3) != strWindowA, "窗口 ID 绑定区间");
    check(aiStoreStatusCode(AiStoreStatus::kLeaseConflict) ==
              std::string("ai_lease_conflict"),
          "lease 冲突错误码固定");
}

void testWindowDurationBoundary() {
    check(kAiTaskStoreMaxWindowDurationUs == 60000000ULL, "窗口硬上限为 60 秒");

    FakeIo exactIo;
    AiTaskCreateCommand exact = makeCreate("project-1", 'q', '0');
    exact.m_u64EpisodeDurationUs = kAiTaskStoreMaxWindowDurationUs;
    exact.m_u64StartUs = 0;
    exact.m_u64EndUs = kAiTaskStoreMaxWindowDurationUs;
    exact.m_strWindowId =
        aiWindowId(exact.m_strTaskId, exact.m_strEpisodeId, exact.m_u64StartUs,
                   exact.m_u64EndUs);
    check(createAiTask(exactIo, exact).m_eStatus == AiStoreStatus::kApplied,
          "恰好 60 秒窗口允许");

    FakeIo tooLongIo;
    AiTaskCreateCommand tooLong = makeCreate("project-1", 's', '1');
    tooLong.m_u64EpisodeDurationUs = kAiTaskStoreMaxWindowDurationUs + 1;
    tooLong.m_u64StartUs = 0;
    tooLong.m_u64EndUs = kAiTaskStoreMaxWindowDurationUs + 1;
    tooLong.m_strWindowId =
        aiWindowId(tooLong.m_strTaskId, tooLong.m_strEpisodeId, tooLong.m_u64StartUs,
                   tooLong.m_u64EndUs);
    check(createAiTask(tooLongIo, tooLong).m_eStatus == AiStoreStatus::kInvalidRequest,
          "60 秒 + 1 微秒窗口拒绝");
}

void testCreateAndPin() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand command = makeCreate(strProject, 'a', '0');
    const AiTaskCreateResult created = createAiTask(io, command);
    check(created.m_eStatus == AiStoreStatus::kApplied, "创建 applied");
    check(created.m_u64Revision == 1, "创建 revision=1");

    const AiTaskReadResult task = getAiTask(io, strProject, idOf('a'));
    check(task.m_bOk && task.m_bFound, "创建后可读任务");
    check(task.m_task.m_eState == AiTaskState::kQueued, "初始 QUEUED");
    check(task.m_task.m_u64CallsUsed == 0 && task.m_task.m_u64MaxHttpCalls == 1,
          "初始预算 0/1");
    check(task.m_task.m_u64HistorySeq == 1, "创建写一条历史");
    check(task.m_task.m_source.m_strPackageId == "pkg-1", "source 固定");

    const AiWindowReadResult window =
        getAiWindow(io, strProject, idOf('a'), command.m_strWindowId);
    check(window.m_bOk && window.m_bFound, "创建后可读窗口");
    check(window.m_window.m_eState == AiWindowState::kPending, "窗口初始 PENDING");

    const AiPinReadResult pin = getAiPin(io, strProject, "pkg-1", 3);
    check(pin.m_bOk && pin.m_bFound && pin.m_pin.m_vRefs.size() == 1, "source pin 已写");
    check(pin.m_pin.m_vRefs[0].m_strKind == "task" &&
              pin.m_pin.m_vRefs[0].m_strTaskId == idOf('a'),
          "source pin 指向任务");

    const AiHistoryReadResult history =
        listAiTaskHistory(io, strProject, idOf('a'), 0, 10);
    check(history.m_bOk && history.m_vEntries.size() == 1, "历史 1 条");
    check(history.m_vEntries[0].m_strEvent == "task_created", "首条历史 task_created");

    const AiTaskCreateResult replayed = createAiTask(io, command);
    check(replayed.m_eStatus == AiStoreStatus::kReplayed, "同内容创建重放");
    const AiHistoryReadResult history2 =
        listAiTaskHistory(io, strProject, idOf('a'), 0, 10);
    check(history2.m_vEntries.size() == 1, "重放不写历史");

    AiTaskCreateCommand conflict = command;
    conflict.m_u64EndUs += 1;
    conflict.m_strWindowId =
        aiWindowId(conflict.m_strTaskId, conflict.m_strEpisodeId, conflict.m_u64StartUs,
                   conflict.m_u64EndUs);
    check(createAiTask(io, conflict).m_eStatus == AiStoreStatus::kConflict,
          "同 task_id 异内容冲突");
    check(io.m_values.size() == 5, "冲突不产生新键");
}

AiFrozenExecutionDescriptor makeAnnotationDescriptor(const AiTaskCreateCommand &command,
                                                     std::uint64_t u64PreviewSourceVersion) {
    AiFrozenExecutionDescriptor descriptor;
    descriptor.m_strTaskId = command.m_strTaskId;
    descriptor.m_strWindowId = command.m_strWindowId;
    descriptor.m_eKind = command.m_eKind;
    descriptor.m_strEpisodeId = command.m_strEpisodeId;
    descriptor.m_u64StartUs = command.m_u64StartUs;
    descriptor.m_u64EndUs = command.m_u64EndUs;
    descriptor.m_source = command.m_source;
    descriptor.m_preview = AiFrozenPreviewRef{command.m_strPreviewPackageId,
                                              command.m_u64PreviewVersion,
                                              command.m_strPreviewManifestDigest};
    descriptor.m_u64PreviewSourceVersion = u64PreviewSourceVersion;
    descriptor.m_previewIndex = AiFrozenPreviewIndexRef{idOf('5'), digestOf('6')};
    descriptor.m_camera = AiFrozenCameraRef{"front", idOf('7'), digestOf('8')};
    descriptor.m_strInputManifestDigest = command.m_strInputManifestDigest;
    descriptor.m_strWorkspaceRawDigest = digestOf('9');
    descriptor.m_model = AiFrozenModelProfile{
        "openai_response", "json_schema", "https://api.openai.com/v1", "gpt-4o",
        "gpt-4o", 2048, std::nullopt, "max_tokens"};
    descriptor.m_vIntervalLabelIds = {idOf('1')};
    descriptor.m_vPointLabelIds = {idOf('2')};
    descriptor.m_vLabelNames = {{idOf('1'), "抓取"}, {idOf('2'), "放置/左臂"}};
    descriptor.m_vArms = {"left"};
    return descriptor;
}

void testLeaseCheck() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand command = makeCreate(strProject, 'l', '0');
    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kApplied,
          "租约复核：创建 applied");
    AiTaskClaimCommand claim = makeClaim(strProject, 'l');
    claim.m_strSessionDigest = digestOf('a');
    check(claimAiTask(io, claim).m_eStatus == AiStoreStatus::kApplied,
          "租约复核：领取 applied");
    const AiTaskLeaseReadResult ok =
        checkAiTaskLease(io, strProject, idOf('l'), "worker-1", digestOf('d'),
                         digestOf('a'), 1000, true);
    check(ok.m_eStatus == AiStoreStatus::kFound && ok.m_task.m_u64Attempt == 1,
          "租约复核：owner/摘要匹配成功");
    check(checkAiTaskLease(io, strProject, idOf('l'), "worker-2", digestOf('d'),
                         digestOf('a'), 1000, true)
                  .m_eStatus == AiStoreStatus::kLeaseConflict,
          "租约复核：错误 owner 拒绝");
    check(checkAiTaskLease(io, strProject, idOf('l'), "worker-1", digestOf('d'),
                           digestOf('b'), 1000, true)
                  .m_eStatus == AiStoreStatus::kLeaseConflict,
          "租约复核：错误会话摘要拒绝");
    check(checkAiTaskLease(io, strProject, idOf('l'), "worker-1", digestOf('e'),
                         digestOf('a'), 1000, true)
                  .m_eStatus == AiStoreStatus::kLeaseConflict,
          "租约复核：错误租约摘要拒绝");
    check(checkAiTaskLease(io, strProject, idOf('l'), "worker-1", digestOf('d'),
                         digestOf('a'), 601000, true)
                  .m_eStatus == AiStoreStatus::kLeaseExpired,
          "租约复核：过期拒绝");
}

void testFrozenDescriptorStore() {
    // 旧预览基版（preview_source_version=1）与较新的标注源版本（source.version=3）分离。
    const std::string strProject = "project-1";
    AiTaskCreateCommand command = makeCreate(strProject, 'x', '0');
    command.m_optFrozenDescriptor = makeAnnotationDescriptor(command, 1);
    check(command.m_optFrozenDescriptor->m_source.m_u64Version == 3 &&
              command.m_optFrozenDescriptor->m_u64PreviewSourceVersion == 1,
          "描述符：预览源版本与标注源版本可以不同");

    FakeIo io;
    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kApplied,
          "描述符：创建 applied");
    const AiTaskReadResult read = getAiTask(io, strProject, command.m_strTaskId);
    check(read.m_bOk && read.m_bFound && read.m_task.m_optFrozenDescriptor.has_value(),
          "描述符：读取返回冻结描述符");
    check(read.m_task.m_optFrozenDescriptor == command.m_optFrozenDescriptor,
          "描述符：读取与创建逐字段一致");
    const std::string strDigest =
        aiFrozenDescriptorDigest(*read.m_task.m_optFrozenDescriptor);
    bool bFoundV2 = false;
    bool bDigestStored = false;
    for (const auto &[strKey, strValue] : io.m_values) {
        if (strValue.find("\"schema\":\"sp_ai_task_v2\"") != std::string::npos) {
            bFoundV2 = true;
            const Json jsRecord = parseJsonStrict(strValue, "task v2");
            bDigestStored = jsRecord.value("frozen_descriptor_digest", std::string()) ==
                                strDigest &&
                            parseJsonStrict(dumpJson(jsRecord["frozen_descriptor"]),
                                            "descriptor") ==
                                aiFrozenDescriptorJson(*command.m_optFrozenDescriptor);
        }
    }
    check(bFoundV2 && bDigestStored, "描述符：v2 记录同批写入规范摘要");

    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kReplayed,
          "描述符：同内容创建重放");

    AiTaskCreateCommand conflict = command;
    conflict.m_optFrozenDescriptor->m_camera.m_strCameraKey = "side";
    check(createAiTask(io, conflict).m_eStatus == AiStoreStatus::kConflict,
          "描述符：同 task 不同描述符冲突");

    AiTaskCreateCommand mismatched = makeCreate(strProject, 'y', '0');
    mismatched.m_optFrozenDescriptor = makeAnnotationDescriptor(command, 1);
    check(createAiTask(io, mismatched).m_eStatus == AiStoreStatus::kInvalidRequest,
          "描述符：与任务事实不一致拒绝");

    FakeIo failIo;
    failIo.m_bFailNextBatch = true;
    AiTaskCreateCommand failCommand = makeCreate(strProject, 'z', '0');
    failCommand.m_optFrozenDescriptor = makeAnnotationDescriptor(failCommand, 1);
    check(createAiTask(failIo, failCommand).m_eStatus == AiStoreStatus::kStorageFailure &&
              failIo.m_values.empty(),
          "描述符：批写失败时不落任何键");

    // 旧 v1 任务：没有描述符，解码保持 nullopt，不补造。
    FakeIo legacyIo;
    AiTaskCreateCommand legacy = makeCreate(strProject, 'w', '0');
    check(createAiTask(legacyIo, legacy).m_eStatus == AiStoreStatus::kApplied,
          "旧记录：v1 创建 applied");
    const AiTaskReadResult legacyRead = getAiTask(legacyIo, strProject, legacy.m_strTaskId);
    check(legacyRead.m_bOk && legacyRead.m_bFound &&
              !legacyRead.m_task.m_optFrozenDescriptor.has_value(),
          "旧记录：解码为无描述符");
    bool bLegacyHasDescriptorKey = false;
    for (const auto &[strKey, strValue] : legacyIo.m_values) {
        if (strValue.find("frozen_descriptor") != std::string::npos) {
            bLegacyHasDescriptorKey = true;
        }
    }
    check(!bLegacyHasDescriptorKey, "旧记录：v1 字节不含描述符键");
    // 旧记录被塞入未知键后必须整条拒绝，而不是按新语义解释。
    for (auto &[strKey, strValue] : legacyIo.m_values) {
        if (strValue.find("\"schema\":\"sp_ai_task_v1\"") != std::string::npos) {
            Json jsRecord = parseJsonStrict(strValue, "legacy record");
            jsRecord["frozen_descriptor"] = Json::object();
            strValue = canonicalJson(jsRecord);
            break;
        }
    }
    check(!getAiTask(legacyIo, strProject, legacy.m_strTaskId).m_bOk,
          "旧记录：v1 精确键集拒绝未知描述符键");
}

void testFrozenDescriptorValidation() {
    AiTaskCreateCommand base = makeCreate("project-1", 'v', '0');
    AiFrozenExecutionDescriptor descriptor = makeAnnotationDescriptor(base, 1);
    std::string strMessage;
    check(validateAiFrozenDescriptor(descriptor, strMessage),
          "描述符校验：合法标注描述符");

    AiFrozenExecutionDescriptor missingName = descriptor;
    missingName.m_vLabelNames.pop_back();
    check(!validateAiFrozenDescriptor(missingName, strMessage),
          "描述符校验：label_names 未覆盖标签 ID");

    // 空标签集与空 label_names 合法（未提升 clip 标签以 note 表达）；arms 仍必须非空。
    AiFrozenExecutionDescriptor noLabels = descriptor;
    noLabels.m_vIntervalLabelIds.clear();
    noLabels.m_vPointLabelIds.clear();
    noLabels.m_vLabelNames.clear();
    check(validateAiFrozenDescriptor(noLabels, strMessage),
          "描述符校验：标注接受空标签与空 label_names");

    AiFrozenExecutionDescriptor noArms = descriptor;
    noArms.m_vArms.clear();
    check(!validateAiFrozenDescriptor(noArms, strMessage),
          "描述符校验：标注任务 arms 不能为空");

    AiFrozenExecutionDescriptor qcInAnnotation = descriptor;
    AiFrozenQcSegment segment;
    segment.m_strEventId = idOf('3');
    segment.m_strKind = "point";
    segment.m_strLabelId = idOf('1');
    segment.m_strLabelName = "抓取";
    segment.m_u64StartUs = 1000000;
    segment.m_u64EndUs = 1000000;
    qcInAnnotation.m_vQcSegments.push_back(segment);
    check(!validateAiFrozenDescriptor(qcInAnnotation, strMessage),
          "描述符校验：标注任务不得带 QC 段");

    AiFrozenExecutionDescriptor badPoint = descriptor;
    badPoint.m_eKind = AiTaskKind::kQcAdvisory;
    badPoint.m_vIntervalLabelIds.clear();
    badPoint.m_vPointLabelIds.clear();
    badPoint.m_vLabelNames.clear();
    badPoint.m_vArms.clear();
    AiFrozenQcSegment point = segment;
    point.m_u64EndUs = 2000000;  // point 却 start != end
    badPoint.m_vQcSegments.push_back(point);
    badPoint.m_optQcAnnotation =
        AiFrozenQcAnnotation{"annotations/e.jsonl", idOf('4'), digestOf('5')};
    check(!validateAiFrozenDescriptor(badPoint, strMessage),
          "描述符校验：point 段 start/end 必须相等");

    AiFrozenExecutionDescriptor r4Chat = descriptor;
    r4Chat.m_model.m_strProtocol = "chat_completions";
    r4Chat.m_model.m_strBaseUrl = "https://api.r4.codes/v1";
    r4Chat.m_model.m_strChatTokenField = "max_completion_tokens";
    check(!validateAiFrozenDescriptor(r4Chat, strMessage),
          "描述符校验：R4 Chat 必须 max_tokens");

    AiFrozenExecutionDescriptor badTemp = descriptor;
    badTemp.m_model.m_optTemperature = 2.5;
    check(!validateAiFrozenDescriptor(badTemp, strMessage),
          "描述符校验：temperature 越界");

    const Json jsDescriptor = aiFrozenDescriptorJson(descriptor);
    AiFrozenExecutionDescriptor reparsed;
    check(parseAiFrozenDescriptorJson(jsDescriptor, reparsed) && reparsed == descriptor,
          "描述符解析：规范对象往返一致");
    Json jsExtra = jsDescriptor;
    jsExtra["tp_extra"] = 1;
    check(!parseAiFrozenDescriptorJson(jsExtra, reparsed),
          "描述符解析：未知顶层键拒绝");
    Json jsMissing = jsDescriptor;
    jsMissing.erase("label_names");
    check(!parseAiFrozenDescriptorJson(jsMissing, reparsed),
          "描述符解析：缺失键拒绝");
}

void testFrozenSyncDescriptorShape() {
    AiTaskCreateCommand command = makeCreate("project-sync", 's', '0');
    command.m_u64EpisodeDurationUs = 10000000;
    command.m_u64StartUs = 0;
    command.m_u64EndUs = 10000000;
    command.m_strWindowId = aiWindowId(command.m_strTaskId, command.m_strEpisodeId,
                                       command.m_u64StartUs, command.m_u64EndUs);
    AiFrozenExecutionDescriptor descriptor = makeAnnotationDescriptor(command, 1);
    descriptor.m_eKind = AiTaskKind::kQcAdvisory;
    descriptor.m_u64StartUs = 0;
    descriptor.m_u64EndUs = 10000000;
    descriptor.m_camera = AiFrozenCameraRef{};
    descriptor.m_vIntervalLabelIds.clear();
    descriptor.m_vPointLabelIds.clear();
    descriptor.m_vLabelNames.clear();
    descriptor.m_vArms.clear();
    descriptor.m_vCameras = {
        AiFrozenCameraRef{"base_0_rgb", idOf('1'), digestOf('1')},
        AiFrozenCameraRef{"left_wrist_0_rgb", idOf('2'), digestOf('2')},
        AiFrozenCameraRef{"right_wrist_0_rgb", idOf('3'), digestOf('3')}};
    AiFrozenQcSegment pointAtZero;
    pointAtZero.m_strEventId = idOf('a');
    pointAtZero.m_strKind = "point";
    pointAtZero.m_strLabelId = idOf('b');
    pointAtZero.m_strLabelName = "起点";
    pointAtZero.m_u64StartUs = 0;
    pointAtZero.m_u64EndUs = 0;
    descriptor.m_vQcSegments.push_back(pointAtZero);
    for (int nIndex = 0; nIndex < 4; ++nIndex) {
        AiFrozenQcSegment segment;
        segment.m_strEventId = idOf(static_cast<char>('c' + nIndex));
        segment.m_strKind = "interval";
        segment.m_strLabelId = idOf(static_cast<char>('d' + nIndex));
        segment.m_strLabelName = "段" + std::to_string(nIndex);
        segment.m_u64StartUs = static_cast<std::uint64_t>(nIndex) * 1000000;
        segment.m_u64EndUs = static_cast<std::uint64_t>(nIndex + 1) * 1000000;
        descriptor.m_vQcSegments.push_back(segment);
    }
    descriptor.m_optQcAnnotation =
        AiFrozenQcAnnotation{"annotations/episode_000000.jsonl", idOf('4'), digestOf('4')};

    std::string strMessage;
    check(validateAiFrozenDescriptor(descriptor, strMessage),
          "同步描述符：三路相机 + 五段（含 0 点）合法");
    const Json js = aiFrozenDescriptorJson(descriptor);
    check(js.contains("cameras") && !js.contains("camera") &&
              js["cameras"].is_array() && js["cameras"].size() == 3 &&
              js["cameras"][0].value("camera_key", std::string()) == "base_0_rgb" &&
              js["cameras"][1].value("camera_key", std::string()) ==
                  "left_wrist_0_rgb" &&
              js["cameras"][2].value("camera_key", std::string()) ==
                  "right_wrist_0_rgb",
          "同步描述符：cameras 数组按授权顺序且不再含 camera");
    const std::string strDigest = aiFrozenDescriptorDigest(descriptor);
    AiFrozenExecutionDescriptor reparsed;
    check(parseAiFrozenDescriptorJson(js, reparsed) && reparsed == descriptor &&
              aiFrozenDescriptorDigest(reparsed) == strDigest,
          "同步描述符：JCS 摘要与解析往返稳定");
    const Json jsOld = aiFrozenDescriptorJson(makeAnnotationDescriptor(command, 1));
    check(jsOld.contains("camera") && !jsOld.contains("cameras"),
          "旧描述符：单相机形状与键逐字保持");

    AiFrozenExecutionDescriptor missingCamera = descriptor;
    missingCamera.m_vCameras.pop_back();
    check(!validateAiFrozenDescriptor(missingCamera, strMessage),
          "同步描述符：缺少一路相机拒绝");
    AiFrozenExecutionDescriptor mixedCamera = descriptor;
    mixedCamera.m_camera = AiFrozenCameraRef{"base_0_rgb", idOf('1'), digestOf('1')};
    check(!validateAiFrozenDescriptor(mixedCamera, strMessage),
          "同步描述符：cameras 与 camera 混用拒绝");
    AiFrozenExecutionDescriptor aliasedBlob = descriptor;
    aliasedBlob.m_vCameras[1].m_strPreviewBlobId = aliasedBlob.m_vCameras[0].m_strPreviewBlobId;
    check(!validateAiFrozenDescriptor(aliasedBlob, strMessage),
          "同步描述符：两个相机键复用同一 preview Blob 拒绝");
    AiFrozenExecutionDescriptor indexAliased = descriptor;
    indexAliased.m_vCameras[0].m_strPreviewBlobId = indexAliased.m_previewIndex.m_strBlobId;
    check(!validateAiFrozenDescriptor(indexAliased, strMessage),
          "同步描述符：相机复用预览索引 Blob 拒绝");
    AiFrozenExecutionDescriptor sameContentDifferentBlob = descriptor;
    sameContentDifferentBlob.m_vCameras[1].m_strPreviewSha256 =
        sameContentDifferentBlob.m_vCameras[0].m_strPreviewSha256;
    check(validateAiFrozenDescriptor(sameContentDifferentBlob, strMessage),
          "同步描述符：独立发布的相同 JPEG/内容 SHA 允许");

    const char *szOut = std::getenv("SP_SYNC_DESCRIPTOR_OUT");
    if (szOut != nullptr && szOut[0] != '\0') {
        // 与 aiClaimTaskV2 的真实 wire 一致：QC 的 labels 必须是空对象，而不是
        // descriptor 存储时的 {"interval":[],"point":[]}。
        Json jsExecution = js;
        jsExecution["labels"] = Json::object();
        std::ofstream stream(szOut, std::ios::out | std::ios::trunc);
        const Json jsClaim = Json{{"schema_version", 3},
                                  {"execution", jsExecution}};
        stream << canonicalJson(jsClaim) << "\n";
        stream.close();
    }
}

void testFrozenDescriptorRealReopen() {
    const std::filesystem::path pathRoot =
        std::filesystem::path("/tmp/opencode") /
        ("sp-ai-task-descriptor-meta-" +
         std::to_string(static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    const std::string strProject = "project-real";
    AiTaskCreateCommand create = makeCreate(strProject, 'm', '0');
    create.m_optFrozenDescriptor = makeAnnotationDescriptor(create, 1);
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-ai-desc-1");
        meta.open();
        MetaStateAiTaskStoreIo io(meta);
        check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
              "描述符重开：创建 applied");
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-ai-desc-2");
        meta.open();
        MetaStateAiTaskStoreIo io(meta);
        const AiTaskReadResult task = getAiTask(io, strProject, create.m_strTaskId);
        check(task.m_bOk && task.m_bFound &&
                  task.m_task.m_optFrozenDescriptor == create.m_optFrozenDescriptor,
              "描述符重开：描述符逐字段保持");
        check(aiFrozenDescriptorDigest(*task.m_task.m_optFrozenDescriptor) ==
                  aiFrozenDescriptorDigest(*create.m_optFrozenDescriptor),
              "描述符重开：规范摘要稳定");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testCreateStorageFailure() {
    FakeIo io;
    const AiTaskCreateCommand command = makeCreate("project-1", 'b', '1');
    io.m_bFailNextBatch = true;
    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kStorageFailure,
          "创建批次失败报 storage_failure");
    check(io.m_values.empty(), "失败批次不留任何键");
    check(!getAiTask(io, "project-1", idOf('b')).m_bFound, "失败后任务不存在");
    check(!getAiPin(io, "project-1", "pkg-1", 3).m_bFound, "失败后 pin 不存在");
    check(listAiTaskHistory(io, "project-1", idOf('b'), 0, 10).m_vEntries.empty(),
          "失败后无历史");

    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kApplied,
          "失败后重试成功");
}

void testProjectScopingAndClaim() {
    FakeIo io;
    const AiTaskCreateCommand command = makeCreate("project-1", 'c', '2');
    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kApplied, "隔离：创建");

    check(!getAiTask(io, "project-2", idOf('c')).m_bFound, "跨项目读任务不可见");
    check(claimAiTask(io, makeClaim("project-2", 'c')).m_eStatus ==
              AiStoreStatus::kNotFound,
          "跨项目 claim 不存在");

    const AiTaskClaimResult claimed =
        claimAiTask(io, makeClaim("project-1", 'c'));
    check(claimed.m_eStatus == AiStoreStatus::kApplied && claimed.m_u64Attempt == 1,
          "首次 claim applied attempt=1");
    const AiTaskReadResult task = getAiTask(io, "project-1", idOf('c'));
    check(task.m_task.m_eState == AiTaskState::kRunning, "claim 后 RUNNING");
    check(task.m_task.m_strOwnerUserId == "worker-1", "owner 持久化");

    const AiTaskClaimResult replay =
        claimAiTask(io, makeClaim("project-1", 'c'));
    check(replay.m_eStatus == AiStoreStatus::kReplayed, "同 claim 重放");
    AiTaskClaimCommand stale = makeClaim("project-1", 'c');
    stale.m_u64ExpectedAttempt = 5;
    check(claimAiTask(io, stale).m_eStatus == AiStoreStatus::kLeaseConflict,
          "旧 expected_attempt 被拒");

    // 旧 attempt 的 begin-call 不得获得授权。
    AiWindowCallCommand oldCall =
        makeCall("project-1", 'c', command.m_strWindowId, 'f');
    oldCall.m_u64Attempt = 2;
    check(beginAiWindowCall(io, oldCall).m_eStatus == AiStoreStatus::kLeaseConflict,
          "旧 attempt begin-call 被拒");
}

void testSingleCallBudgetAndReplay() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand create = makeCreate(strProject, 'd', '3');
    driveToRunning(io, strProject, create);

    AiWindowCallCommand call = makeCall(strProject, 'd', create.m_strWindowId, '1');
    const AiWindowCallResult first = beginAiWindowCall(io, call);
    check(first.m_eStatus == AiStoreStatus::kApplied && first.m_bAuthorized,
          "首次 begin-call 授权");
    check(first.m_u64CallNumber == 1, "call_number=1");

    const AiTaskReadResult afterFirst = getAiTask(io, strProject, idOf('d'));
    check(afterFirst.m_task.m_u64CallsUsed == 1, "预算扣记 calls_used=1");

    const AiWindowCallResult replay = beginAiWindowCall(io, call);
    check(replay.m_eStatus == AiStoreStatus::kReplayed && !replay.m_bAuthorized,
          "同 key/digest 重放不再授权");
    check(getAiTask(io, strProject, idOf('d')).m_task.m_u64CallsUsed == 1,
          "重放不重复扣预算");

    // 模拟重新打开：状态复制到新 IO，持久化 marker 仍然阻止第二次授权。
    FakeIo reopened;
    reopened.m_values = io.m_values;
    const AiWindowCallResult reopenReplay = beginAiWindowCall(reopened, call);
    check(reopenReplay.m_eStatus == AiStoreStatus::kReplayed &&
              !reopenReplay.m_bAuthorized,
          "重开后同 key 仍不再授权");

    AiWindowCallCommand second = makeCall(strProject, 'd', create.m_strWindowId, '2');
    second.m_strRequestDigest = digestOf('9');
    check(beginAiWindowCall(reopened, second).m_eStatus ==
              AiStoreStatus::kBudgetExhausted,
          "第二次调用请求预算耗尽");
    check(getAiTask(io, strProject, idOf('d')).m_task.m_u64CallsUsed == 1,
          "预算拒绝不改状态");

    AiWindowCallCommand sameKeyOtherDigest = call;
    sameKeyOtherDigest.m_strRequestDigest = digestOf('8');
    check(beginAiWindowCall(io, sameKeyOtherDigest).m_eStatus ==
              AiStoreStatus::kConflict,
          "同 key 异 request_digest 冲突");
}

void testCallRejections() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand create = makeCreate(strProject, 'e', '4');
    driveToRunning(io, strProject, create);

    AiWindowCallCommand wrongProject = makeCall("project-2", 'e', create.m_strWindowId, '3');
    check(beginAiWindowCall(io, wrongProject).m_eStatus == AiStoreStatus::kNotFound,
          "跨项目 begin-call 不存在");

    AiWindowCallCommand wrongOwner = makeCall(strProject, 'e', create.m_strWindowId, '3');
    wrongOwner.m_strOwnerUserId = "worker-2";
    check(beginAiWindowCall(io, wrongOwner).m_eStatus == AiStoreStatus::kLeaseConflict,
          "错 owner begin-call 被拒");

    AiWindowCallCommand expired = makeCall(strProject, 'e', create.m_strWindowId, '3', 601000);
    check(beginAiWindowCall(io, expired).m_eStatus == AiStoreStatus::kLeaseExpired,
          "过期 lease begin-call 被拒");
    check(getAiTask(io, strProject, idOf('e')).m_task.m_u64CallsUsed == 0,
          "拒绝不扣预算");
}

void testResultAtomicity() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand create = makeCreate(strProject, 'f', '5');
    driveToCall(io, strProject, create, '4');

    const AiTaskReadResult beforeTask = getAiTask(io, strProject, idOf('f'));
    const AiWindowReadResult beforeWindow =
        getAiWindow(io, strProject, idOf('f'), create.m_strWindowId);
    const AiHistoryReadResult beforeHistory =
        listAiTaskHistory(io, strProject, idOf('f'), 0, 10);

    io.m_bFailNextBatch = true;
    const AiWindowResultResult failed =
        recordAiWindowResult(io, makeResult(strProject, 'f', create.m_strWindowId, '4'));
    check(failed.m_eStatus == AiStoreStatus::kStorageFailure,
          "结果批次失败报 storage_failure");
    const AiTaskReadResult afterTask = getAiTask(io, strProject, idOf('f'));
    const AiWindowReadResult afterWindow =
        getAiWindow(io, strProject, idOf('f'), create.m_strWindowId);
    check(afterTask.m_task.m_u64Revision == beforeTask.m_task.m_u64Revision,
          "结果失败不改任务 revision");
    check(afterWindow.m_window.m_eState == AiWindowState::kRunning &&
              !afterWindow.m_window.m_optResult.has_value(),
          "结果失败窗口仍 RUNNING 无结果");
    check(listAiTaskHistory(io, strProject, idOf('f'), 0, 10).m_vEntries.size() ==
              beforeHistory.m_vEntries.size(),
          "结果失败不写历史");
    check(!getAiPin(io, strProject, "result-pkg", 2).m_bFound,
          "结果失败不写结果 pin");

    const AiWindowResultResult applied =
        recordAiWindowResult(io, makeResult(strProject, 'f', create.m_strWindowId, '4'));
    check(applied.m_eStatus == AiStoreStatus::kApplied, "重试结果 applied");
    check(applied.m_eWindowState == AiWindowState::kSucceeded, "窗口 SUCCEEDED");
    const AiPinReadResult resultPin = getAiPin(io, strProject, "result-pkg", 2);
    check(resultPin.m_bOk && resultPin.m_bFound, "成功结果写结果 pin");
    check(resultPin.m_pin.m_vRefs.size() == 1 &&
              resultPin.m_pin.m_vRefs[0].m_strKind == "result",
          "结果 pin 指向结果");

    const AiWindowResultResult replay =
        recordAiWindowResult(io, makeResult(strProject, 'f', create.m_strWindowId, '4'));
    check(replay.m_eStatus == AiStoreStatus::kReplayed, "同结果重放");
    AiWindowResultCommand conflict =
        makeResult(strProject, 'f', create.m_strWindowId, '4');
    conflict.m_optResult->m_strResultDigest = digestOf('6');
    check(recordAiWindowResult(io, conflict).m_eStatus ==
              AiStoreStatus::kResultConflict,
          "同窗口异结果冲突");
    check(getAiWindow(io, strProject, idOf('f'), create.m_strWindowId)
              .m_window.m_optResult->m_strResultDigest == digestOf('5'),
          "冲突不覆盖原结果");
}

void testResultRejections() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand create = makeCreate(strProject, 'g', '6');
    driveToCall(io, strProject, create, '5');

    AiWindowResultCommand wrongProject =
        makeResult("project-2", 'g', create.m_strWindowId, '5');
    check(recordAiWindowResult(io, wrongProject).m_eStatus == AiStoreStatus::kNotFound,
          "跨项目结果不存在");

    AiWindowResultCommand wrongOwner =
        makeResult(strProject, 'g', create.m_strWindowId, '5');
    wrongOwner.m_strOwnerUserId = "worker-2";
    check(recordAiWindowResult(io, wrongOwner).m_eStatus ==
              AiStoreStatus::kLeaseConflict,
          "错 owner 结果被拒");

    AiWindowResultCommand oldAttempt =
        makeResult(strProject, 'g', create.m_strWindowId, '5');
    oldAttempt.m_u64Attempt = 2;
    check(recordAiWindowResult(io, oldAttempt).m_eStatus ==
              AiStoreStatus::kLeaseConflict,
          "旧 attempt 结果被拒");

    AiWindowResultCommand expired =
        makeResult(strProject, 'g', create.m_strWindowId, '5');
    expired.m_i64NowMs = 601000;
    check(recordAiWindowResult(io, expired).m_eStatus ==
              AiStoreStatus::kLeaseExpired,
          "过期 lease 结果被拒");

    AiWindowResultCommand badCall =
        makeResult(strProject, 'g', create.m_strWindowId, '6');
    check(recordAiWindowResult(io, badCall).m_eStatus ==
              AiStoreStatus::kStateConflict,
          "未授权 call 结果被拒");

    const AiWindowReadResult window =
        getAiWindow(io, strProject, idOf('g'), create.m_strWindowId);
    check(window.m_window.m_eState == AiWindowState::kRunning &&
              !window.m_window.m_optResult.has_value(),
          "所有拒绝都不改窗口");
}

void testFinalizeAndHistoryPin() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand create = makeCreate(strProject, 'h', '7');
    driveToCall(io, strProject, create, '7');
    check(recordAiWindowResult(io, makeResult(strProject, 'h', create.m_strWindowId, '7'))
              .m_eStatus == AiStoreStatus::kApplied,
          "终态前置：结果 applied");

    const AiTaskFinalizeResult finalized =
        finalizeAiTask(io, makeFinalize(strProject, 'h'));
    check(finalized.m_eStatus == AiStoreStatus::kApplied &&
              finalized.m_eTaskState == AiTaskState::kSucceeded,
          "终态 SUCCEEDED");

    const AiTaskReadResult task = getAiTask(io, strProject, idOf('h'));
    check(task.m_task.m_eState == AiTaskState::kSucceeded &&
              task.m_task.m_bHasCompletedAt,
          "任务终态与完成时间持久化");
    check(task.m_task.m_u64HistorySeq == 5, "创建/领取/调用/结果/终态共 5 条历史");

    const AiHistoryReadResult page =
        listAiTaskHistory(io, strProject, idOf('h'), 0, 10);
    check(page.m_bOk && page.m_vEntries.size() == 5 && !page.m_bTruncated,
          "历史完整可读");
    check(page.m_vEntries.back().m_strEvent == "task_succeeded",
          "末条历史 task_succeeded");
    const AiHistoryReadResult after =
        listAiTaskHistory(io, strProject, idOf('h'), 4, 10);
    check(after.m_vEntries.size() == 1 && after.m_vEntries[0].m_u64Seq == 5,
          "历史 after_seq 续读");

    const AiPinReadResult sourcePin = getAiPin(io, strProject, "pkg-1", 3);
    check(sourcePin.m_bFound && sourcePin.m_pin.m_vRefs.size() == 1,
          "终态保留 source pin");
    const AiPinReadResult resultPin = getAiPin(io, strProject, "result-pkg", 2);
    check(resultPin.m_bFound && resultPin.m_pin.m_vRefs.size() == 1,
          "终态保留结果 pin");

    const AiTaskFinalizeResult replay =
        finalizeAiTask(io, makeFinalize(strProject, 'h'));
    check(replay.m_eStatus == AiStoreStatus::kReplayed, "同终态重放");
    check(listAiTaskHistory(io, strProject, idOf('h'), 0, 10).m_vEntries.size() == 5,
          "终态重放不重复历史");

    check(finalizeAiTask(io, makeFinalize(strProject, 'h', AiTaskOutcome::kFailed))
              .m_eStatus == AiStoreStatus::kStateConflict,
          "另一终态冲突");

    // 终态后旧 attempt/owner 也不能写。
    AiWindowResultCommand late = makeResult(strProject, 'h', create.m_strWindowId, '7');
    late.m_u64Attempt = 2;
    check(recordAiWindowResult(io, late).m_eStatus == AiStoreStatus::kStateConflict,
          "终态后结果被拒");
}

void testFailedResultFinalize() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand create = makeCreate(strProject, 'i', '8');
    driveToCall(io, strProject, create, '8');
    check(recordAiWindowResult(io, makeResult(strProject, 'i', create.m_strWindowId, '8',
                                              AiWindowOutcome::kInvalid))
              .m_eStatus == AiStoreStatus::kApplied,
          "失败结果 applied");

    const AiTaskFinalizeResult finalized =
        finalizeAiTask(io, makeFinalize(strProject, 'i', AiTaskOutcome::kFailed));
    check(finalized.m_eStatus == AiStoreStatus::kApplied &&
              finalized.m_eTaskState == AiTaskState::kFailed,
          "失败窗口可提交 FAILED");
    check(!getAiPin(io, strProject, "result-pkg", 2).m_bFound,
          "失败结果不写结果 pin");
    check(getAiPin(io, strProject, "pkg-1", 3).m_bFound,
          "失败任务仍保留 source pin");
}

void testFinalizeRejections() {
    FakeIo io;
    const std::string strProject = "project-1";
    const AiTaskCreateCommand create = makeCreate(strProject, 'j', '9');
    driveToCall(io, strProject, create, '9');

    check(finalizeAiTask(io, makeFinalize(strProject, 'j')).m_eStatus ==
              AiStoreStatus::kStateConflict,
          "窗口未终态不能 finalize");

    AiTaskFinalizeCommand wrongOwner = makeFinalize(strProject, 'j');
    wrongOwner.m_strOwnerUserId = "worker-2";
    check(finalizeAiTask(io, wrongOwner).m_eStatus == AiStoreStatus::kLeaseConflict,
          "错 owner finalize 被拒");

    AiTaskFinalizeCommand expired = makeFinalize(strProject, 'j');
    expired.m_i64NowMs = 601000;
    check(finalizeAiTask(io, expired).m_eStatus == AiStoreStatus::kLeaseExpired,
          "过期 lease finalize 被拒");
    check(getAiTask(io, strProject, idOf('j')).m_task.m_eState ==
              AiTaskState::kRunning,
          "拒绝不改任务终态");
}

void testQcTargetPinsSeparate() {
    FakeIo io;
    AiTaskCreateCommand command = makeCreate("project-1", 'p', '0');
    configureQcTarget(command, "qc-pkg", 4);
    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kApplied,
          "分离 QC pin：创建 applied");
    check(countPinWrites(io) == 3, "source/preview/QC target 各写一个 pin 键");

    const AiPinReadResult sourcePin = getAiPin(io, "project-1", "pkg-1", 3);
    check(sourcePin.m_bFound && sourcePin.m_pin.m_vRefs.size() == 1 &&
              sourcePin.m_pin.m_vRefs[0].m_strKind == "task",
          "source pin 只含 task 引用");
    const AiPinReadResult qcPin = getAiPin(io, "project-1", "qc-pkg", 4);
    check(qcPin.m_bFound && qcPin.m_pin.m_vRefs.size() == 1 &&
              qcPin.m_pin.m_vRefs[0].m_strKind == "qc_target",
          "QC target pin 只含 qc_target 引用");
}

void testQcTargetPinsMerged() {
    FakeIo io;
    AiTaskCreateCommand command = makeCreate("project-1", 'u', '0');
    configureQcTarget(command, "pkg-1", 3);
    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kApplied,
          "同包/版 QC pin：创建 applied");
    check(countPinWrites(io) == 2, "同包/版 QC 合并，preview 独立键");

    const AiPinReadResult pin = getAiPin(io, "project-1", "pkg-1", 3);
    check(pin.m_bFound && pin.m_pin.m_vRefs.size() == 2, "同键合并两条引用");
    bool bTask = false;
    bool bQc = false;
    for (const AiPinRef &ref : pin.m_pin.m_vRefs) {
        if (ref.m_strKind == "task") bTask = true;
        if (ref.m_strKind == "qc_target") bQc = true;
    }
    check(bTask && bQc, "同键同时保护 source 与 QC target");
}

void testPinRefCapacityProtected() {
    FakeIo io;
    const std::string strProject = "project-cap";
    for (int nIndex = 0; nIndex < 31; ++nIndex) {
        const char cTask = static_cast<char>('a' + nIndex);
        check(createAiTask(io, makeCreate(strProject, cTask, '0')).m_eStatus ==
                  AiStoreStatus::kApplied,
              "容量前置：31 个 task 引用");
    }
    const AiPinReadResult before = getAiPin(io, strProject, "pkg-1", 3);
    check(before.m_bFound && before.m_pin.m_vRefs.size() == 31,
          "容量前置：pin 已有 31 条引用");

    AiTaskCreateCommand qc = makeCreate(strProject, '0', '1');
    configureQcTarget(qc, "pkg-1", 3);
    check(createAiTask(io, qc).m_eStatus == AiStoreStatus::kCapacityExceeded,
          "QC target 加入后超过 pin 引用上限被拒");
    check(!getAiTask(io, strProject, qc.m_strTaskId).m_bFound,
          "超限不写 task");
    check(getAiPin(io, strProject, "pkg-1", 3).m_pin.m_vRefs.size() == 31,
          "超限不改变既有 pin");
}

void testQcTargetPinFailureAtomic() {
    FakeIo io;
    AiTaskCreateCommand command = makeCreate("project-1", 'v', '0');
    configureQcTarget(command, "qc-fail-pkg", 7);
    io.m_bFailNextBatch = true;
    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kStorageFailure,
          "QC 双 pin 创建失败不确认施加");
    check(!getAiTask(io, "project-1", command.m_strTaskId).m_bFound,
          "失败后无 task");
    check(!getAiPin(io, "project-1", "pkg-1", 3).m_bFound,
          "失败后无 source pin");
    check(!getAiPin(io, "project-1", "qc-fail-pkg", 7).m_bFound,
          "失败后无 QC target pin");
    check(listAiTaskHistory(io, "project-1", command.m_strTaskId, 0, 10)
              .m_vEntries.empty(),
          "失败后无历史");

    check(createAiTask(io, command).m_eStatus == AiStoreStatus::kApplied,
          "QC 双 pin 失败后重试成功");
    check(getAiPin(io, "project-1", "qc-fail-pkg", 7).m_bFound,
          "重试后 QC target pin 存在");
}

void testQcTargetAndInvalidShapes() {
    FakeIo io;
    AiTaskCreateCommand qc = makeCreate("project-1", 'k', '0');
    qc.m_eKind = AiTaskKind::kQcAdvisory;
    qc.m_target = AiTargetCommand{};
    qc.m_target.m_eKind = AiTaskKind::kQcAdvisory;
    qc.m_target.m_quality.m_strSubmissionId = idOf('9');
    qc.m_target.m_quality.m_strAnnotationDigest = digestOf('a');
    qc.m_target.m_quality.m_u64Round = 2;
    qc.m_target.m_quality.m_qcRef =
        AiQcRef{"qc-pkg", 4, digestOf('b'), digestOf('a'), "rules-1"};
    check(createAiTask(io, qc).m_eStatus == AiStoreStatus::kApplied, "QC target 创建");

    AiTaskCreateCommand mixed = qc;
    mixed.m_target.m_annotation.m_u64LabelRevision = 1;
    check(createAiTask(io, mixed).m_eStatus == AiStoreStatus::kInvalidRequest,
          "QC target 混入 annotation 被拒");

    AiTaskCreateCommand badWindow = makeCreate("project-1", 'l', '0');
    badWindow.m_strWindowId = idOf('z');
    check(createAiTask(io, badWindow).m_eStatus == AiStoreStatus::kInvalidRequest,
          "非派生 window_id 被拒");

    AiTaskCreateCommand outside = makeCreate("project-1", 'm', '0');
    outside.m_u64EndUs = outside.m_u64EpisodeDurationUs + 1;
    outside.m_strWindowId = aiWindowId(outside.m_strTaskId, outside.m_strEpisodeId,
                                       outside.m_u64StartUs, outside.m_u64EndUs);
    check(createAiTask(io, outside).m_eStatus == AiStoreStatus::kInvalidRequest,
          "超出 Episode 时长被拒");
}

void testRealMetaStateReopenAndPrewriteFailure() {
    const std::filesystem::path pathRoot =
        std::filesystem::path("/tmp/opencode") /
        ("sp-ai-task-store-meta-" +
         std::to_string(static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);

    const std::string strProject = "project-real";
    AiTaskCreateCommand create = makeCreate(strProject, 'r', '0');
    configureQcTarget(create, "qc-real-pkg", 4);
    AiTaskClaimCommand claim = makeClaim(strProject, 'a');
    claim.m_strTaskId = create.m_strTaskId;
    AiWindowCallCommand call = makeCall(strProject, 'a', create.m_strWindowId, '7');
    call.m_strTaskId = create.m_strTaskId;

    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-ai-1");
        meta.open();
        MetaStateAiTaskStoreIo io(meta);
        check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
              "真实 MetaState：创建 applied");
        check(claimAiTask(io, claim).m_eStatus == AiStoreStatus::kApplied,
              "真实 MetaState：领取 applied");
        const AiWindowCallResult firstCall = beginAiWindowCall(io, call);
        check(firstCall.m_eStatus == AiStoreStatus::kApplied &&
                  firstCall.m_bAuthorized && firstCall.m_u64CallNumber == 1,
              "真实 MetaState：首次调用授权");
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-ai-2");
        meta.open();
        MetaStateAiTaskStoreIo io(meta);
        const AiTaskReadResult task = getAiTask(io, strProject, create.m_strTaskId);
        check(task.m_bOk && task.m_bFound &&
                  task.m_task.m_eState == AiTaskState::kRunning &&
                  task.m_task.m_u64CallsUsed == 1,
              "重开后 task 运行态与预算保持");
        check(getAiPin(io, strProject, "pkg-1", 3).m_bFound,
              "重开后 source pin 存在");
        const AiPinReadResult qcPin =
            getAiPin(io, strProject, "qc-real-pkg", 4);
        check(qcPin.m_bFound && qcPin.m_pin.m_vRefs.size() == 1 &&
                  qcPin.m_pin.m_vRefs[0].m_strKind == "qc_target",
              "重开后 QC target pin 存在");

        const AiWindowCallResult replay = beginAiWindowCall(io, call);
        check(replay.m_eStatus == AiStoreStatus::kReplayed &&
                  !replay.m_bAuthorized,
              "重开后同 call marker 不再授权");

        // 测试缝：调用底层 DB 之前返回，证明 prewrite 失败无持久写；不模拟真实 EIO。
        meta.failNextBatchForTest();
        AiTaskCreateCommand failCreate = makeCreate(strProject, 's', '1');
        configureQcTarget(failCreate, "qc-fail-real", 9);
        failCreate.m_source = AiSourceRef{"pkg-fail-real", 9, digestOf('7')};
        check(createAiTask(io, failCreate).m_eStatus == AiStoreStatus::kStorageFailure,
              "真实 MetaState：prewrite 失败不确认施加");
        check(!getAiTask(io, strProject, failCreate.m_strTaskId).m_bFound,
              "prewrite 失败后无 task");
        check(!getAiPin(io, strProject, "pkg-fail-real", 9).m_bFound,
              "prewrite 失败后无 source pin");
        check(!getAiPin(io, strProject, "qc-fail-real", 9).m_bFound,
              "prewrite 失败后无 QC target pin");
        check(listAiTaskHistory(io, strProject, failCreate.m_strTaskId, 0, 10)
                  .m_vEntries.empty(),
              "prewrite 失败后无历史");

        check(createAiTask(io, failCreate).m_eStatus == AiStoreStatus::kApplied,
              "prewrite 失败后重试成功");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

void testExpireReleasesPinsAndTombstone() {
    FakeIo io;
    const std::string strProject = "project-exp";
    AiTaskCreateCommand create = makeCreate(strProject, 'x', '0');
    check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
          "过期：创建 applied");
    const AiTaskReadResult before = getAiTask(io, strProject, create.m_strTaskId);
    check(before.m_bOk && before.m_task.m_i64ExpiresAtMs > 0,
          "过期：冻结 deadline 可读");
    AiTaskExpireCommand expire;
    expire.m_strProjectId = strProject;
    expire.m_strTaskId = create.m_strTaskId;
    expire.m_u64ExpectedRevision = before.m_task.m_u64Revision;
    expire.m_i64DeadlineMs = before.m_task.m_i64ExpiresAtMs;
    expire.m_i64NowMs = expire.m_i64DeadlineMs;
    const AiTaskExpireResult expired = expireAiTask(io, expire);
    check(expired.m_eStatus == AiStoreStatus::kApplied &&
              expired.m_eTaskState == AiTaskState::kExpired,
          "过期：确定性 applied + EXPIRED");
    const AiTaskReadResult after = getAiTask(io, strProject, create.m_strTaskId);
    check(after.m_bOk && after.m_task.m_eState == AiTaskState::kExpired,
          "过期：任务历史状态保留");
    check(!getAiPin(io, strProject, "pkg-1", 3).m_bFound,
          "过期：source pin 已释放");
    check(!getAiPin(io, strProject, "pkg-preview", 2).m_bFound,
          "过期：preview pin 已释放");
    check(io.m_values.contains(aiTaskTombstoneKey(strProject, create.m_strTaskId)),
          "过期：墓碑写入");
    check(expireAiTask(io, expire).m_eStatus == AiStoreStatus::kReplayed,
          "过期：同 deadline 重放");
    check(createAiTask(io, create).m_eStatus == AiStoreStatus::kStateConflict,
          "过期：旧创建/回执不能重建任务或 pin");
}

void testExpireMergedPins() {
    FakeIo io;
    const std::string strProject = "project-merge";
    AiTaskCreateCommand create = makeCreate(strProject, 'y', '0');
    create.m_strPreviewPackageId = "pkg-1";
    create.m_u64PreviewVersion = 3;
    create.m_strPreviewManifestDigest = digestOf('e');
    configureQcTarget(create, "pkg-1", 3);
    check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
          "合并 pin：创建 applied");
    const AiPinReadResult merged = getAiPin(io, strProject, "pkg-1", 3);
    check(merged.m_bFound && merged.m_pin.m_vRefs.size() == 3,
          "合并 pin：source/preview/QC 同键三引用");
    const AiTaskReadResult task = getAiTask(io, strProject, create.m_strTaskId);
    AiTaskExpireCommand expire;
    expire.m_strProjectId = strProject;
    expire.m_strTaskId = create.m_strTaskId;
    expire.m_u64ExpectedRevision = task.m_task.m_u64Revision;
    expire.m_i64DeadlineMs = task.m_task.m_i64ExpiresAtMs;
    expire.m_i64NowMs = expire.m_i64DeadlineMs;
    check(expireAiTask(io, expire).m_eStatus == AiStoreStatus::kApplied,
          "合并 pin：过期 applied");
    check(!getAiPin(io, strProject, "pkg-1", 3).m_bFound,
          "合并 pin：三引用全部释放后删除 pin 键");
}

void testExpireRetainsResult() {
    FakeIo io;
    const std::string strProject = "project-retain";
    AiTaskCreateCommand create = makeCreate(strProject, 'z', '0');
    driveToCall(io, strProject, create, '7');
    const AiTaskReadResult running = getAiTask(io, strProject, create.m_strTaskId);
    AiWindowResultCommand result = makeResult(strProject, 'a', create.m_strWindowId, '7');
    result.m_strTaskId = create.m_strTaskId;
    check(recordAiWindowResult(io, result).m_eStatus == AiStoreStatus::kApplied,
          "保留期：成功结果 applied");
    AiTaskFinalizeCommand finalize = makeFinalize(strProject, 'a');
    finalize.m_strTaskId = create.m_strTaskId;
    check(finalizeAiTask(io, finalize).m_eStatus == AiStoreStatus::kApplied,
          "保留期：任务 SUCCEEDED");
    const AiTaskReadResult done = getAiTask(io, strProject, create.m_strTaskId);
    check(done.m_bOk && done.m_task.m_i64RetainUntilMs > 0,
          "保留期：retain_until 已冻结");

    AiTaskExpireCommand expire;
    expire.m_strProjectId = strProject;
    expire.m_strTaskId = create.m_strTaskId;
    expire.m_u64ExpectedRevision = done.m_task.m_u64Revision;
    expire.m_i64DeadlineMs = done.m_task.m_i64ExpiresAtMs;
    expire.m_i64NowMs = done.m_task.m_i64RetainUntilMs - 1;
    check(expireAiTask(io, expire).m_eStatus == AiStoreStatus::kResultRetained,
          "保留期：短 TTL 内拒绝释放");
    check(getAiPin(io, strProject, "result-pkg", 2).m_bFound,
          "保留期：result pin 仍在");
    expire.m_i64NowMs = done.m_task.m_i64RetainUntilMs + 1;
    check(expireAiTask(io, expire).m_eStatus == AiStoreStatus::kApplied,
          "保留期：TTL 后释放 applied");
    check(!getAiPin(io, strProject, "result-pkg", 2).m_bFound,
          "保留期：result pin 已释放");
    (void)running;
}

void testExpireRealMetaStateReopen() {
    const std::filesystem::path pathRoot =
        std::filesystem::path("/tmp/opencode") /
        ("sp-ai-task-expire-meta-" +
         std::to_string(static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    const std::string strProject = "project-exp-real";
    AiTaskCreateCommand create = makeCreate(strProject, 'w', '0');
    AiTaskExpireCommand expire;
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-ai-exp-1");
        meta.open();
        MetaStateAiTaskStoreIo io(meta);
        check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
              "过期重启：创建 applied");
        const AiTaskReadResult task = getAiTask(io, strProject, create.m_strTaskId);
        expire.m_strProjectId = strProject;
        expire.m_strTaskId = create.m_strTaskId;
        expire.m_u64ExpectedRevision = task.m_task.m_u64Revision;
        expire.m_i64DeadlineMs = task.m_task.m_i64ExpiresAtMs;
        expire.m_i64NowMs = expire.m_i64DeadlineMs;
        check(expireAiTask(io, expire).m_eStatus == AiStoreStatus::kApplied,
              "过期重启：过期 applied");
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-ai-exp-2");
        meta.open();
        MetaStateAiTaskStoreIo io(meta);
        const AiTaskReadResult task = getAiTask(io, strProject, create.m_strTaskId);
        check(task.m_bOk && task.m_task.m_eState == AiTaskState::kExpired,
              "过期重启：EXPIRED 状态保留");
        check(!getAiPin(io, strProject, "pkg-1", 3).m_bFound,
              "过期重启：source pin 仍不存在");
        check(expireAiTask(io, expire).m_eStatus == AiStoreStatus::kReplayed,
              "过期重启：重放为 replayed");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

std::string taskKeyOf(const std::string &strProjectId, const std::string &strTaskId) {
    return aiTaskProjectPrefix(strProjectId) + sp::engine::encodeSegment(strTaskId);
}

bool scanHasTask(const AiTaskExpireScanResult &result, const std::string &strTaskId) {
    for (const AiTaskExpireCommand &command : result.m_vCandidates) {
        if (command.m_strTaskId == strTaskId) return true;
    }
    return false;
}

void testExpireScanPaginationAndCandidates() {
    FakeIo io;
    const std::string strProject = "project-scan";
    std::vector<AiTaskCreateCommand> creates;
    for (char cTask : {'1', '2', '3'}) {
        AiTaskCreateCommand create = makeCreate(strProject, cTask, '0');
        check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
              "扫描：前置创建 applied");
        creates.push_back(std::move(create));
    }
    AiTaskCreateCommand other = makeCreate("project-scan-other", '9', '0');
    check(createAiTask(io, other).m_eStatus == AiStoreStatus::kApplied,
          "扫描：其它项目前置创建 applied");

    const std::int64_t i64Deadline = 1000 + kAiTaskStoreDefaultExpiresMs;
    AiTaskExpireScanRequest emptyRequest;
    emptyRequest.m_strProjectId = "project-scan-empty";
    emptyRequest.m_nMaxRows = 10;
    emptyRequest.m_i64NowMs = i64Deadline;
    const AiTaskExpireScanResult emptyPage =
        scanAiTaskExpireCandidates(io, emptyRequest);
    check(emptyPage.m_eStatus == AiTaskExpireScanStatus::kOk &&
              emptyPage.m_vCandidates.empty() && !emptyPage.m_bHasMore &&
              emptyPage.m_strNextCursor.empty(),
          "扫描：空项目返回空页而不报错");
    AiTaskExpireScanRequest request;
    request.m_strProjectId = strProject;
    request.m_nMaxRows = 2;
    request.m_i64NowMs = i64Deadline;

    const AiTaskExpireScanResult first = scanAiTaskExpireCandidates(io, request);
    check(first.m_eStatus == AiTaskExpireScanStatus::kOk,
          "扫描：首页 ok");
    check(first.m_vCandidates.size() == 2 && first.m_bHasMore,
          "扫描：首页只返回 2 条且标记还有更多");
    check(!first.m_strNextCursor.empty(), "扫描：首页给出续扫游标");
    for (const AiTaskExpireCommand &command : first.m_vCandidates) {
        check(command.m_strProjectId == strProject, "扫描：候选项目限定");
        check(command.m_u64ExpectedRevision == 1, "扫描：候选冻结 revision");
        check(command.m_i64DeadlineMs == i64Deadline, "扫描：候选冻结 deadline");
        check(command.m_i64NowMs == i64Deadline, "扫描：候选回显 now_ms");
    }
    for (const AiTaskCreateCommand &create : creates) {
        const AiTaskReadResult task = getAiTask(io, strProject, create.m_strTaskId);
        check(task.m_bOk && task.m_task.m_eState == AiTaskState::kQueued &&
                  task.m_task.m_u64Revision == 1 && task.m_task.m_i64ExpiresAtMs > 0,
              "扫描：只读，不改变任务状态/revision");
    }

    request.m_strAfterKey = first.m_strNextCursor;
    const AiTaskExpireScanResult second = scanAiTaskExpireCandidates(io, request);
    check(second.m_eStatus == AiTaskExpireScanStatus::kOk &&
              second.m_vCandidates.size() == 1 && !second.m_bHasMore,
          "扫描：第二页收尾且不重复");
    check(!scanHasTask(second, first.m_vCandidates[0].m_strTaskId),
          "扫描：排他游标不重复上页候选");
    check(!scanHasTask(second, other.m_strTaskId),
          "扫描：不跨项目返回候选");

    AiTaskClaimCommand claim = makeClaim(strProject, 'a');
    claim.m_strTaskId = first.m_vCandidates[0].m_strTaskId;
    check(claimAiTask(io, claim).m_eStatus == AiStoreStatus::kApplied,
          "扫描：CAS 前置领取成功");
    AiTaskExpireCommand stale = first.m_vCandidates[0];
    stale.m_i64NowMs += 1;
    check(expireAiTask(io, stale).m_eStatus == AiStoreStatus::kConflict,
          "扫描：记录 revision 已变化时既有 expire 路径拒绝 CAS");

    const AiTaskExpireResult expired = expireAiTask(io, first.m_vCandidates[1]);
    check(expired.m_eStatus == AiStoreStatus::kApplied,
          "扫描：未变化候选可由既有 expire 路径施加");

    request.m_strAfterKey.clear();
    request.m_nMaxRows = 10;
    const AiTaskExpireScanResult afterExpire = scanAiTaskExpireCandidates(io, request);
    check(afterExpire.m_eStatus == AiTaskExpireScanStatus::kOk &&
              afterExpire.m_vCandidates.size() == 2 &&
              !scanHasTask(afterExpire, first.m_vCandidates[1].m_strTaskId),
          "扫描：EXPIRED 记录被跳过，剩余候选仍返回");
}

void testExpireScanSkipsNonDueAndFailed() {
    FakeIo io;
    const std::string strProject = "project-scan-due";
    AiTaskCreateCommand queued = makeCreate(strProject, 'b', '0');
    check(createAiTask(io, queued).m_eStatus == AiStoreStatus::kApplied,
          "非到期：queued 创建");
    AiTaskCreateCommand running = makeCreate(strProject, 'c', '0');
    driveToRunning(io, strProject, running);

    AiTaskCreateCommand failed = makeCreate(strProject, 'd', '0');
    driveToCall(io, strProject, failed, '8');
    AiWindowResultCommand failedResult =
        makeResult(strProject, 'a', failed.m_strWindowId, '8',
                   AiWindowOutcome::kInvalid);
    failedResult.m_strTaskId = failed.m_strTaskId;
    check(recordAiWindowResult(io, failedResult).m_eStatus == AiStoreStatus::kApplied,
          "非到期：失败结果 applied");
    AiTaskFinalizeCommand failedFinalize =
        makeFinalize(strProject, 'a', AiTaskOutcome::kFailed);
    failedFinalize.m_strTaskId = failed.m_strTaskId;
    check(finalizeAiTask(io, failedFinalize).m_eStatus == AiStoreStatus::kApplied,
          "非到期：FAILED 终态 applied");

    const std::int64_t i64Deadline = 1000 + kAiTaskStoreDefaultExpiresMs;
    AiTaskExpireScanRequest request;
    request.m_strProjectId = strProject;
    request.m_nMaxRows = 10;
    request.m_i64NowMs = i64Deadline - 1;
    check(scanAiTaskExpireCandidates(io, request).m_vCandidates.empty(),
          "非到期：deadline 之前一律不返回候选");

    request.m_i64NowMs = i64Deadline;
    const AiTaskExpireScanResult due = scanAiTaskExpireCandidates(io, request);
    check(due.m_eStatus == AiTaskExpireScanStatus::kOk &&
              due.m_vCandidates.size() == 3,
          "非到期：到期时 queued/running/failed 都返回");
    check(scanHasTask(due, queued.m_strTaskId) &&
              scanHasTask(due, running.m_strTaskId) &&
              scanHasTask(due, failed.m_strTaskId),
          "非到期：三类状态各自有候选");
    for (const AiTaskExpireCommand &command : due.m_vCandidates) {
        check(command.m_i64DeadlineMs == i64Deadline,
              "非到期：候选 deadline 来自冻结记录");
    }
}

void testExpireScanRunningActiveLease() {
    FakeIo io;
    const std::string strProject = "project-scan-lease";
    AiTaskCreateCommand create = makeCreate(strProject, 'k', '0');
    check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
          "活跃租约：前置创建 applied");
    AiTaskClaimCommand claim = makeClaim(strProject, 'a', 1700000, 2300000);
    claim.m_strTaskId = create.m_strTaskId;
    const AiTaskClaimResult claimed = claimAiTask(io, claim);
    check(claimed.m_eStatus == AiStoreStatus::kApplied,
          "活跃租约：截止日之后仍可领取（租约跨过冻结期限）");

    AiTaskExpireScanRequest request;
    request.m_strProjectId = strProject;
    request.m_nMaxRows = 10;
    request.m_i64NowMs = 1000 + kAiTaskStoreDefaultExpiresMs;
    const AiTaskExpireScanResult atDeadline =
        scanAiTaskExpireCandidates(io, request);
    check(atDeadline.m_eStatus == AiTaskExpireScanStatus::kOk &&
              atDeadline.m_vCandidates.empty(),
          "活跃租约：任务期限已到但租约未到期时不返回 RUNNING 候选");
    request.m_i64NowMs = claim.m_i64LeaseExpiresMs - 1;
    check(scanAiTaskExpireCandidates(io, request).m_vCandidates.empty(),
          "活跃租约：租约到期前 1ms 仍不返回");
    request.m_i64NowMs = claim.m_i64LeaseExpiresMs;
    const AiTaskExpireScanResult leaseExpired =
        scanAiTaskExpireCandidates(io, request);
    check(leaseExpired.m_eStatus == AiTaskExpireScanStatus::kOk &&
              leaseExpired.m_vCandidates.size() == 1,
          "活跃租约：租约与任务期限都到期后才返回候选");
    check(leaseExpired.m_vCandidates[0].m_u64ExpectedRevision ==
                  claimed.m_u64Revision &&
              leaseExpired.m_vCandidates[0].m_i64DeadlineMs ==
                  1000 + kAiTaskStoreDefaultExpiresMs,
          "活跃租约：候选仍引用冻结 revision/deadline");
    check(expireAiTask(io, leaseExpired.m_vCandidates[0]).m_eStatus ==
              AiStoreStatus::kApplied,
          "活跃租约：租约到期后既有 expire CAS 可施加");
}

void testExpireScanSucceededRetention() {
    FakeIo io;
    const std::string strProject = "project-scan-retain";
    AiTaskCreateCommand create = makeCreate(strProject, 'e', '0');
    driveToCall(io, strProject, create, '7');
    AiWindowResultCommand result =
        makeResult(strProject, 'a', create.m_strWindowId, '7');
    result.m_strTaskId = create.m_strTaskId;
    check(recordAiWindowResult(io, result).m_eStatus == AiStoreStatus::kApplied,
          "保留期扫描：成功结果 applied");
    AiTaskFinalizeCommand finalize = makeFinalize(strProject, 'a');
    finalize.m_strTaskId = create.m_strTaskId;
    check(finalizeAiTask(io, finalize).m_eStatus == AiStoreStatus::kApplied,
          "保留期扫描：SUCCEEDED applied");
    const AiTaskReadResult task = getAiTask(io, strProject, create.m_strTaskId);
    check(task.m_bOk && task.m_task.m_eState == AiTaskState::kSucceeded &&
              task.m_task.m_i64RetainUntilMs > task.m_task.m_i64ExpiresAtMs,
          "保留期扫描：retention 晚于任务期限");

    AiTaskExpireScanRequest request;
    request.m_strProjectId = strProject;
    request.m_nMaxRows = 10;
    request.m_i64NowMs = task.m_task.m_i64ExpiresAtMs;
    check(scanAiTaskExpireCandidates(io, request).m_vCandidates.empty(),
          "保留期扫描：越过任务期限但未过 retention 不返回");
    request.m_i64NowMs = task.m_task.m_i64RetainUntilMs - 1;
    check(scanAiTaskExpireCandidates(io, request).m_vCandidates.empty(),
          "保留期扫描：retention 前 1ms 不返回");
    request.m_i64NowMs = task.m_task.m_i64RetainUntilMs;
    const AiTaskExpireScanResult due = scanAiTaskExpireCandidates(io, request);
    check(due.m_eStatus == AiTaskExpireScanStatus::kOk &&
              due.m_vCandidates.size() == 1,
          "保留期扫描：同时越过 expires_at 与 retain_until 才返回");
    check(due.m_vCandidates[0].m_u64ExpectedRevision == task.m_task.m_u64Revision &&
              due.m_vCandidates[0].m_i64DeadlineMs == task.m_task.m_i64ExpiresAtMs,
          "保留期扫描：候选 revision/deadline 精确");
    check(expireAiTask(io, due.m_vCandidates[0]).m_eStatus == AiStoreStatus::kApplied,
          "保留期扫描：候选可由既有 expire 路径释放");
    request.m_i64NowMs = task.m_task.m_i64RetainUntilMs + 1;
    check(scanAiTaskExpireCandidates(io, request).m_vCandidates.empty(),
          "保留期扫描：EXPIRED 后不再返回");
}

void testExpireScanFailClosed() {
    FakeIo io;
    const std::string strProject = "project-scan-corrupt";
    AiTaskCreateCommand create = makeCreate(strProject, 'f', '0');
    check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
          "损坏扫描：前置创建 applied");
    const std::string strKey = taskKeyOf(strProject, create.m_strTaskId);
    const std::string strOriginal = io.m_values.at(strKey);
    const std::int64_t i64Deadline = 1000 + kAiTaskStoreDefaultExpiresMs;
    AiTaskExpireScanRequest request;
    request.m_strProjectId = strProject;
    request.m_nMaxRows = 10;
    request.m_i64NowMs = i64Deadline;

    io.m_values[strKey] = "{}";
    const AiTaskExpireScanResult corruptValue = scanAiTaskExpireCandidates(io, request);
    check(corruptValue.m_eStatus == AiTaskExpireScanStatus::kCorruptRecord &&
              corruptValue.m_vCandidates.empty() &&
              corruptValue.m_strNextCursor.empty() && !corruptValue.m_bHasMore,
          "损坏扫描：值损坏整页 fail-closed 且不前进游标");
    io.m_values[strKey] = strOriginal;

    const std::string strWrongKey = strKey + "/extra";
    io.m_values[strWrongKey] = strOriginal;
    check(scanAiTaskExpireCandidates(io, request).m_eStatus ==
              AiTaskExpireScanStatus::kCorruptRecord,
          "损坏扫描：非规范任务键 fail-closed");
    io.m_values.erase(strWrongKey);

    AiTaskCreateCommand other = makeCreate("project-scan-foreign", '7', '0');
    check(createAiTask(io, other).m_eStatus == AiStoreStatus::kApplied,
          "损坏扫描：异项目任务创建");
    const std::string strForeignValue =
        io.m_values.at(taskKeyOf(other.m_strProjectId, other.m_strTaskId));
    io.m_values[strKey] = strForeignValue;
    check(scanAiTaskExpireCandidates(io, request).m_eStatus ==
              AiTaskExpireScanStatus::kCorruptRecord,
          "损坏扫描：记录身份与键不一致 fail-closed");
    io.m_values[strKey] = strOriginal;

    io.m_vLastBatch.clear();
    io.m_bFailNextScan = true;
    const AiTaskExpireScanResult failed = scanAiTaskExpireCandidates(io, request);
    check(failed.m_eStatus == AiTaskExpireScanStatus::kScanFailure &&
              failed.m_vCandidates.empty(),
          "损坏扫描：读取失败不返回部分候选");
    check(io.m_vLastBatch.empty(), "损坏扫描：扫描不写盘");
}

void testExpireScanInvalidRequestAndByteBound() {
    FakeIo io;
    const std::string strProject = "project-scan-limit";
    AiTaskCreateCommand first = makeCreate(strProject, '8', '0');
    AiTaskCreateCommand second = makeCreate(strProject, '9', '0');
    check(createAiTask(io, first).m_eStatus == AiStoreStatus::kApplied &&
              createAiTask(io, second).m_eStatus == AiStoreStatus::kApplied,
          "上限扫描：前置创建 applied");
    const std::int64_t i64Deadline = 1000 + kAiTaskStoreDefaultExpiresMs;

    AiTaskExpireScanRequest request;
    request.m_strProjectId = strProject;
    request.m_nMaxRows = 10;
    request.m_i64NowMs = i64Deadline;
    AiTaskExpireScanRequest bad = request;
    bad.m_nMaxRows = 0;
    check(scanAiTaskExpireCandidates(io, bad).m_eStatus ==
              AiTaskExpireScanStatus::kInvalidRequest,
          "上限扫描：0 行拒绝");
    bad = request;
    bad.m_nMaxRows = kAiTaskExpireScanMaxRows + 1;
    check(scanAiTaskExpireCandidates(io, bad).m_eStatus ==
              AiTaskExpireScanStatus::kInvalidRequest,
          "上限扫描：超过行硬上限拒绝");
    bad = request;
    bad.m_u64MaxBytes = 0;
    check(scanAiTaskExpireCandidates(io, bad).m_eStatus ==
              AiTaskExpireScanStatus::kInvalidRequest,
          "上限扫描：0 字节拒绝");
    bad = request;
    bad.m_u64MaxBytes = kAiTaskExpireScanMaxBytes + 1;
    check(scanAiTaskExpireCandidates(io, bad).m_eStatus ==
              AiTaskExpireScanStatus::kInvalidRequest,
          "上限扫描：超过字节硬上限拒绝");
    bad = request;
    bad.m_i64NowMs = 0;
    check(scanAiTaskExpireCandidates(io, bad).m_eStatus ==
              AiTaskExpireScanStatus::kInvalidRequest,
          "上限扫描：缺省 now_ms 拒绝");
    bad = request;
    bad.m_strProjectId.clear();
    check(scanAiTaskExpireCandidates(io, bad).m_eStatus ==
              AiTaskExpireScanStatus::kInvalidRequest,
          "上限扫描：空项目拒绝");
    bad = request;
    bad.m_strAfterKey = aiTaskProjectPrefix("project-scan-else") + "x";
    check(scanAiTaskExpireCandidates(io, bad).m_eStatus ==
              AiTaskExpireScanStatus::kInvalidRequest,
          "上限扫描：异项目游标拒绝");

    request.m_u64MaxBytes = 1;
    const AiTaskExpireScanResult oversized = scanAiTaskExpireCandidates(io, request);
    check(oversized.m_eStatus == AiTaskExpireScanStatus::kByteLimitExceeded &&
              oversized.m_vCandidates.empty() && oversized.m_strNextCursor.empty() &&
              !oversized.m_bHasMore && oversized.m_u64BytesRead == 0,
          "上限扫描：首条超预算 fail-closed 空页且不前进");

    const std::string strFirstKey = taskKeyOf(strProject, first.m_strTaskId);
    const std::uint64_t u64FirstEntryBytes = static_cast<std::uint64_t>(
        strFirstKey.size() + io.m_values.at(strFirstKey).size());
    request.m_u64MaxBytes = u64FirstEntryBytes;
    const AiTaskExpireScanResult firstPage = scanAiTaskExpireCandidates(io, request);
    check(firstPage.m_eStatus == AiTaskExpireScanStatus::kOk &&
              firstPage.m_vCandidates.size() == 1 && firstPage.m_bHasMore &&
              firstPage.m_u64BytesRead == u64FirstEntryBytes,
          "上限扫描：刚好容纳首条并标记续扫，统计字节精确");
    request.m_strAfterKey = firstPage.m_strNextCursor;
    request.m_u64MaxBytes = kAiTaskExpireScanMaxBytes;
    const AiTaskExpireScanResult secondPage = scanAiTaskExpireCandidates(io, request);
    check(secondPage.m_eStatus == AiTaskExpireScanStatus::kOk &&
              secondPage.m_vCandidates.size() == 1 && !secondPage.m_bHasMore,
          "上限扫描：续扫收尾不重复");
}

void testExpireScanRealMetaState() {
    const std::filesystem::path pathRoot =
        std::filesystem::path("/tmp/opencode") /
        ("sp-ai-task-scan-meta-" +
         std::to_string(static_cast<long long>(::getpid())));
    std::error_code ecRemove;
    std::filesystem::remove_all(pathRoot, ecRemove);
    const std::string strProject = "project-scan-real";
    std::vector<AiTaskCreateCommand> creates;
    for (char cTask : {'a', 'b', 'c'}) {
        creates.push_back(makeCreate(strProject, cTask, '0'));
    }
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-ai-scan-1");
        meta.open();
        MetaStateAiTaskStoreIo io(meta);
        for (const AiTaskCreateCommand &create : creates) {
            check(createAiTask(io, create).m_eStatus == AiStoreStatus::kApplied,
                  "真实扫描：创建 applied");
        }
        const std::string strTaskPrefix = aiTaskProjectPrefix(strProject);
        const MetaState::BoundedScanResult legacyFirst = meta.scanPrefixBounded(
            MetaState::cfMeta(), strTaskPrefix, "", 10, 1);
        check(legacyFirst.m_bOk && legacyFirst.m_vEntries.size() == 1 &&
                  legacyFirst.m_bHasMore && !legacyFirst.m_bOversizedFirst,
              "真实扫描：默认模式保留 inclusive/首条超预算接受语义");
        const std::string strFirstScannedKey = legacyFirst.m_vEntries[0].m_strKey;
        const MetaState::BoundedScanResult exclusiveNext = meta.scanPrefixBounded(
            MetaState::cfMeta(), strTaskPrefix, strFirstScannedKey, 10, 1,
            /*bStartKeyExclusive=*/true);
        check(exclusiveNext.m_bOk && !exclusiveNext.m_vEntries.empty() &&
                  exclusiveNext.m_vEntries[0].m_strKey != strFirstScannedKey,
              "真实扫描：排他游标跳过起点键");
        const MetaState::BoundedScanResult strictOversized = meta.scanPrefixBounded(
            MetaState::cfMeta(), strTaskPrefix, "", 10, 1,
            /*bStartKeyExclusive=*/false, /*bStrictBytes=*/true);
        check(!strictOversized.m_bOk && strictOversized.m_bOversizedFirst &&
                  strictOversized.m_vEntries.empty() &&
                  strictOversized.m_u64BytesRead == 0,
              "真实扫描：严格模式首条超预算 fail-closed 空页");

        const std::int64_t i64Deadline = 1000 + kAiTaskStoreDefaultExpiresMs;
        AiTaskExpireScanRequest request;
        request.m_strProjectId = strProject;
        request.m_nMaxRows = 2;
        request.m_i64NowMs = i64Deadline;
        const AiTaskExpireScanResult first = scanAiTaskExpireCandidates(io, request);
        check(first.m_eStatus == AiTaskExpireScanStatus::kOk &&
                  first.m_vCandidates.size() == 2 && first.m_bHasMore,
              "真实扫描：首页有界且可续扫");
        check(first.m_u64BytesRead > 0 &&
                  first.m_u64BytesRead <= request.m_u64MaxBytes,
              "真实扫描：页字节统计不为 0 且不超请求预算");
        request.m_strAfterKey = first.m_strNextCursor;
        const AiTaskExpireScanResult second = scanAiTaskExpireCandidates(io, request);
        check(second.m_eStatus == AiTaskExpireScanStatus::kOk &&
                  second.m_vCandidates.size() == 1 && !second.m_bHasMore,
              "真实扫描：第二页收尾");
        check(expireAiTask(io, second.m_vCandidates[0]).m_eStatus ==
                  AiStoreStatus::kApplied,
              "真实扫描：候选可由既有 expire 路径施加");
        request.m_strAfterKey.clear();
        request.m_nMaxRows = 10;
        const AiTaskExpireScanResult afterExpire =
            scanAiTaskExpireCandidates(io, request);
        check(afterExpire.m_eStatus == AiTaskExpireScanStatus::kOk &&
                  afterExpire.m_vCandidates.size() == 2,
              "真实扫描：EXPIRED 记录被跳过");
        meta.resetScanCounter();
        request.m_u64MaxBytes = 1;
        const AiTaskExpireScanResult oversized =
            scanAiTaskExpireCandidates(io, request);
        check(oversized.m_eStatus == AiTaskExpireScanStatus::kByteLimitExceeded &&
                  oversized.m_vCandidates.empty() &&
                  oversized.m_strNextCursor.empty() &&
                  !oversized.m_bHasMore && oversized.m_u64BytesRead == 0,
              "真实扫描：首条超预算 fail-closed 空页且不前进");
        check(meta.scanCounter() == 0,
              "真实扫描：首条超预算未物化/未计入扫描条目");
        request.m_u64MaxBytes = kAiTaskExpireScanMaxBytes;
        const std::string strCorruptKey = taskKeyOf(strProject, creates[0].m_strTaskId);
        const std::optional<std::string> optOriginalTask =
            meta.getGeneric(MetaState::cfMeta(), strCorruptKey);
        check(optOriginalTask.has_value(), "真实扫描：损坏注入前任务存在");
        check(meta.putGeneric(MetaState::cfMeta(), strCorruptKey, "{}"),
              "真实扫描：损坏记录注入");
        const AiTaskExpireScanResult corruptRecord =
            scanAiTaskExpireCandidates(io, request);
        check(corruptRecord.m_eStatus == AiTaskExpireScanStatus::kCorruptRecord &&
                  corruptRecord.m_vCandidates.empty() &&
                  corruptRecord.m_strNextCursor.empty(),
              "真实扫描：损坏记录整页 fail-closed");
        check(optOriginalTask.has_value() &&
                  meta.putGeneric(MetaState::cfMeta(), strCorruptKey, *optOriginalTask),
              "真实扫描：恢复原任务记录");
        meta.failNextScanForTest();
        const AiTaskExpireScanResult failed = scanAiTaskExpireCandidates(io, request);
        check(failed.m_eStatus == AiTaskExpireScanStatus::kScanFailure &&
                  failed.m_vCandidates.empty(),
              "真实扫描：迭代器错误 fail-closed");
        meta.close();
    }
    {
        MetaState meta(makeMetaConfig(pathRoot), "unit-ai-scan-2");
        meta.open();
        MetaStateAiTaskStoreIo io(meta);
        AiTaskExpireScanRequest request;
        request.m_strProjectId = strProject;
        request.m_nMaxRows = 10;
        request.m_i64NowMs = 1000 + kAiTaskStoreDefaultExpiresMs;
        const AiTaskExpireScanResult reopened = scanAiTaskExpireCandidates(io, request);
        check(reopened.m_eStatus == AiTaskExpireScanStatus::kOk &&
                  reopened.m_vCandidates.size() == 2,
              "真实扫描：重开后仍能按同一语义找到剩余候选");
        meta.close();
    }
    std::filesystem::remove_all(pathRoot, ecRemove);
}

}  // namespace

int main() {
    testHelpers();
    testWindowDurationBoundary();
    testCreateAndPin();
    testCreateStorageFailure();
    testLeaseCheck();
    testFrozenDescriptorStore();
    testFrozenDescriptorValidation();
    testFrozenSyncDescriptorShape();
    testFrozenDescriptorRealReopen();
    testProjectScopingAndClaim();
    testSingleCallBudgetAndReplay();
    testCallRejections();
    testResultAtomicity();
    testResultRejections();
    testFinalizeAndHistoryPin();
    testFailedResultFinalize();
    testFinalizeRejections();
    testQcTargetPinsSeparate();
    testQcTargetPinsMerged();
    testPinRefCapacityProtected();
    testQcTargetPinFailureAtomic();
    testQcTargetAndInvalidShapes();
    testRealMetaStateReopenAndPrewriteFailure();
    testExpireReleasesPinsAndTombstone();
    testExpireMergedPins();
    testExpireRetainsResult();
    testExpireRealMetaStateReopen();
    testExpireScanPaginationAndCandidates();
    testExpireScanSkipsNonDueAndFailed();
    testExpireScanRunningActiveLease();
    testExpireScanSucceededRetention();
    testExpireScanFailClosed();
    testExpireScanInvalidRequestAndByteBound();
    testExpireScanRealMetaState();

    if (g_nFailures != 0) {
        std::cerr << g_nFailures << " / " << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "all " << g_nChecks << " checks passed\n";
    return 0;
}
