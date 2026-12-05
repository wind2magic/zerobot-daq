/**
 * @file collection_attribution_store_unit.cpp
 * @brief 采集任务归属差异事件 staged 持久化的窄单测（内存只读缝，无引擎/网络/时钟）。
 *
 * 覆盖：首条事件 + 独立 current pointer 同批暂存、同身份重放先于 predecessor/可变证据、
 * 内容/predecessor 冲突、只读有界 listing 的 cursor/limit/watermark/issuer、坏记录与
 * 存储失败、失败不写父集合。
 */

#include <cstdint>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/collection_attribution_store.h"

namespace {

using sp::Json;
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

std::string hexText(char cChar, std::size_t nLength) {
    return std::string(nLength, cChar);
}

CollectionTaskFixedRef makeTaskRef(char cId, std::uint64_t u64Revision, char cSha) {
    return CollectionTaskFixedRef{hexText(cId, 32), u64Revision, hexText(cSha, 64)};
}

CollectionOrderFixedRef makeOrderRef(char cId, std::uint64_t u64Revision, char cSha) {
    return CollectionOrderFixedRef{hexText(cId, 32), u64Revision, hexText(cSha, 64)};
}

CollectionAttributionActualFacts makeActual(const std::string &strEpisodeId) {
    CollectionAttributionActualFacts subject;
    subject.m_strEpisodeId = strEpisodeId;
    subject.m_strSourceGroupId = hexText('f', 64);
    subject.m_artifact = CollectionArtifactFixedRef{"package-1", 1, hexText('b', 64),
                                                    "raw/episode.h5", hexText('c', 64)};
    subject.m_strTaskId = "pick_cup";
    subject.m_strSceneId = "table_01";
    subject.m_strInstruction = "pick cup and place it on the tray";
    subject.m_strOperatorId = "operator_1";
    subject.m_strRobotId = "robot_1";
    subject.m_strStartedAt = "2026-10-17T00:00:00Z";
    return subject;
}

CollectionAttributionSubjectIdentity makeRegisteredSubject(
    const std::string &strEpisodeId) {
    CollectionAttributionSubjectIdentity subject;
    subject.m_eKind = CollectionAttributionSubjectKind::kRegisteredEpisodePin;
    subject.m_strEpisodeId = strEpisodeId;
    subject.m_strSourceGroupId = hexText('f', 64);
    subject.m_optArtifact = CollectionArtifactFixedRef{
        "package-1", 1, hexText('b', 64), "raw/episode.h5", hexText('c', 64)};
    return subject;
}

CollectionAttributionSubjectIdentity makeReceiptSubject(const std::string &strEpisodeId) {
    CollectionAttributionSubjectIdentity subject;
    subject.m_eKind = CollectionAttributionSubjectKind::kReceiptItem;
    subject.m_strEpisodeId = strEpisodeId;
    subject.m_strTransferId = "transfer-1";
    subject.m_strItemSha256 = hexText('a', 64);
    return subject;
}

CollectionAttributionReview makeReview(const CollectionTaskFixedRef &taskRef,
                                       const CollectionOrderFixedRef &orderRef) {
    CollectionAttributionReview review;
    review.m_eDecision = CollectionAttributionDecision::kResolve;
    review.m_strReason = "verified correction";
    review.m_optResolvedTaskRef = taskRef;
    review.m_optResolvedOrderRef = orderRef;
    return review;
}

CollectionAttributionResult makeDecision(CollectionAttributionDecision eDecision) {
    CollectionAttributionResult result;
    switch (eDecision) {
        case CollectionAttributionDecision::kResolve:
            result.m_eRule = CollectionAttributionRule::kAcceptedResolve;
            break;
        case CollectionAttributionDecision::kNoCredit:
            result.m_eRule = CollectionAttributionRule::kAcceptedNoCredit;
            break;
        case CollectionAttributionDecision::kHold:
            result.m_eRule = CollectionAttributionRule::kAcceptedHold;
            break;
    }
    result.m_strCode = kCollectionAttributionCodeAccepted;
    result.m_jsDecisionEvent = Json{{"kind", "collection_attribution_decision"},
                                    {"decision", detail::decisionCode(eDecision)}};
    return result;
}

CollectionAttributionStageRequest makeRequest(const std::string &strRecordId,
                                              const std::string &strSupersedes,
                                              const std::string &strEpisodeId) {
    CollectionAttributionStageRequest request;
    request.m_strProjectId = "project-1";
    request.m_strCollectionTaskId = hexText('a', 32);
    request.m_strRecordId = strRecordId;
    request.m_strSupersedesRecordId = strSupersedes;
    request.m_strActor = "actor-1";
    request.m_strDecidedAt = "2026-10-18T00:00:00Z";
    request.m_subject = makeRegisteredSubject(strEpisodeId);
    request.m_optActualSnapshot = makeActual(strEpisodeId);
    request.m_review = makeReview(makeTaskRef('a', 1, '2'), makeOrderRef('b', 1, '4'));
    request.m_decision = makeDecision(CollectionAttributionDecision::kResolve);
    return request;
}

class MemoryReadState final : public CollectionAttributionReadState {
public:
    std::map<std::string, std::string> m_map;
    bool m_bFailGet = false;
    bool m_bFailScan = false;
    int m_nGetCalls = 0;
    int m_nScanCalls = 0;

    CollectionAttributionReadValue get(const std::string &strKey) override {
        ++m_nGetCalls;
        if (m_bFailGet) return CollectionAttributionReadValue{};
        const auto iter = m_map.find(strKey);
        if (iter == m_map.end()) {
            return CollectionAttributionReadValue{true, false, std::string()};
        }
        return CollectionAttributionReadValue{true, true, iter->second};
    }

    CollectionAttributionReadPage scanPrefix(const std::string &strPrefix,
                                             const std::string &strStartKey,
                                             std::size_t nMaxEntries,
                                             std::uint64_t u64MaxBytes) override {
        ++m_nScanCalls;
        CollectionAttributionReadPage page;
        if (m_bFailScan) return page;
        page.m_bOk = true;
        auto iter = strStartKey.empty() ? m_map.lower_bound(strPrefix)
                                        : m_map.lower_bound(strStartKey);
        std::uint64_t u64Bytes = 0;
        for (; iter != m_map.end(); ++iter) {
            if (iter->first.rfind(strPrefix, 0) != 0) break;
            if (page.m_vEntries.size() >= nMaxEntries) {
                page.m_bHasMore = true;
                break;
            }
            if (u64Bytes + iter->second.size() > u64MaxBytes &&
                !page.m_vEntries.empty()) {
                page.m_bHasMore = true;
                break;
            }
            page.m_vEntries.push_back(
                CollectionAttributionReadEntry{iter->first, iter->second});
            u64Bytes += iter->second.size();
        }
        return page;
    }
};

void installWrites(MemoryReadState &read,
                   const std::vector<MetaState::RawWrite> &vWrites) {
    for (const MetaState::RawWrite &write : vWrites) {
        if (write.m_bDelete) {
            read.m_map.erase(write.m_strKey);
        } else {
            read.m_map[write.m_strKey] = write.m_strValue;
        }
    }
}

bool hasDerivedKey(const Json &jsValue) {
    if (jsValue.is_object()) {
        for (const auto &item : jsValue.items()) {
            const std::string &strKey = item.key();
            if (strKey.find("count") != std::string::npos ||
                strKey.find("qualif") != std::string::npos) {
                return true;
            }
            if (hasDerivedKey(item.value())) return true;
        }
    } else if (jsValue.is_array()) {
        for (const Json &jsItem : jsValue) {
            if (hasDerivedKey(jsItem)) return true;
        }
    }
    return false;
}

std::string recordIdOf(const Json &jsEvent) {
    return jsEvent.value("record_id", std::string());
}

void stageToMemory(MemoryReadState &read, const CollectionAttributionStageRequest &request) {
    std::vector<MetaState::RawWrite> vWrites;
    const CollectionAttributionStageResult result =
        stageCollectionAttributionDecision(read, request, vWrites);
    check(result.m_eOutcome == CollectionAttributionStageOutcome::kStored,
          "fixture: staged " + request.m_strRecordId);
    installWrites(read, vWrites);
}

void testStageReplayConflictAndPredecessor() {
    MemoryReadState read;
    const std::string strEventKey =
        collectionAttributionEventKey("project-1", hexText('a', 32), "rec-1");
    const std::string strCurrentKey =
        collectionAttributionCurrentKey("project-1", hexText('a', 32), "episode-1");
    const CollectionAttributionStageRequest request = makeRequest("rec-1", "", "episode-1");

    std::vector<MetaState::RawWrite> vParent;
    vParent.push_back(MetaState::rawPut("meta", "parent-sentinel", "parent"));
    const CollectionAttributionStageResult staged =
        stageCollectionAttributionDecision(read, request, vParent);
    check(staged.m_eOutcome == CollectionAttributionStageOutcome::kStored,
          "staged：首条事件成功");
    check(vParent.size() == 3, "staged：仅追加事件 + current 两条写入");
    check(vParent[1].m_strKey == strEventKey, "staged：事件键按 project+task+record");
    check(vParent[2].m_strKey == strCurrentKey, "staged：current pointer 独立键");
    check(staged.m_strContentSha256 ==
              collectionAttributionContentDigest(request.m_subject, request.m_review),
          "staged：content digest 精确覆盖 subject/review");
    check(staged.m_jsEvent["kind"] == "collection_attribution_difference" &&
              !staged.m_jsEvent.contains("reported") &&
              !hasDerivedKey(staged.m_jsEvent),
          "staged：事件只含归一化 subject/review，无 reported/计数");
    check(staged.m_jsEvent["subject"]["artifact"]["sha256"] == hexText('c', 64),
          "staged：registered_episode_pin 包含 authoritative artifact pin");
    installWrites(read, vParent);

    // 故意破坏 current pointer：重放必须在检查 predecessor/可变证据之前返回首条结果。
    Json jsBrokenCurrent = {{"schema_version", 1},
                            {"kind", "collection_attribution_current"},
                            {"project_id", "project-1"},
                            {"collection_task_id", hexText('a', 32)},
                            {"episode_id", "episode-1"},
                            {"record_id", "other-record"}};
    read.m_map[strCurrentKey] = jsBrokenCurrent.dump();

    CollectionAttributionStageRequest replay = request;
    replay.m_strActor = "actor-2";
    replay.m_strDecidedAt = "2026-10-19T00:00:00Z";
    // 历史重放不要求新的 decision/actual 证据仍可用。
    replay.m_decision = CollectionAttributionResult{};
    replay.m_optActualSnapshot.reset();
    const int nGetCallsBeforeReplay = read.m_nGetCalls;
    std::vector<MetaState::RawWrite> vReplayWrites;
    const CollectionAttributionStageResult replayed =
        stageCollectionAttributionDecision(read, replay, vReplayWrites);
    check(replayed.m_eOutcome == CollectionAttributionStageOutcome::kReplayed,
          "replay：同 identity/content 重放首条结果");
    check(vReplayWrites.empty(), "replay：不追加写入");
    check(read.m_nGetCalls == nGetCallsBeforeReplay + 1,
          "replay：只读事件键，不检查 current/predecessor");
    check(replayed.m_jsEvent["actor"] == "actor-1" &&
              replayed.m_jsEvent["decided_at"] == "2026-10-18T00:00:00Z" &&
              replayed.m_jsEvent["actual"]["episode_id"] == "episode-1",
          "replay：保留首次 platform actor/time/actual，不能冒用新请求");

    CollectionAttributionStageRequest predecessorConflict = request;
    predecessorConflict.m_strSupersedesRecordId = "other-record";
    std::vector<MetaState::RawWrite> vPredecessorConflictWrites;
    const CollectionAttributionStageResult predecessorConflicted =
        stageCollectionAttributionDecision(read, predecessorConflict,
                                           vPredecessorConflictWrites);
    check(predecessorConflicted.m_eOutcome == CollectionAttributionStageOutcome::kConflict &&
              predecessorConflicted.m_strCode ==
                  kCollectionAttributionStoreCodeContentConflict,
          "conflict：同 record 不同 predecessor 失败关闭");
    check(vPredecessorConflictWrites.empty(), "conflict：predecessor 差异不追加写入");

    CollectionAttributionStageRequest repinned = request;
    repinned.m_subject.m_optArtifact = CollectionArtifactFixedRef{
        "package-2", 1, hexText('d', 64), "raw/episode-repinned.h5", hexText('e', 64)};
    std::vector<MetaState::RawWrite> vRepinnedWrites;
    const CollectionAttributionStageResult repinConflict =
        stageCollectionAttributionDecision(read, repinned, vRepinnedWrites);
    check(repinConflict.m_eOutcome == CollectionAttributionStageOutcome::kConflict &&
              repinConflict.m_strCode == kCollectionAttributionStoreCodeContentConflict,
          "conflict：同 record_id 重 pin 到不同 artifact 失败关闭");
    check(vRepinnedWrites.empty(), "conflict：artifact 变化不追加写入");

    CollectionAttributionStageRequest conflict = request;
    conflict.m_review.m_strReason = "different review";
    std::vector<MetaState::RawWrite> vConflictWrites;
    const CollectionAttributionStageResult conflicted =
        stageCollectionAttributionDecision(read, conflict, vConflictWrites);
    check(conflicted.m_eOutcome == CollectionAttributionStageOutcome::kConflict &&
              conflicted.m_strCode == kCollectionAttributionStoreCodeContentConflict,
          "conflict：同 record 不同内容失败关闭");
    check(vConflictWrites.empty(), "conflict：不追加写入");

    CollectionAttributionStageRequest firstWithPred = makeRequest("rec-x", "rec-0", "episode-1");
    std::vector<MetaState::RawWrite> vNoCurrentWrites;
    const CollectionAttributionStageResult noCurrent =
        stageCollectionAttributionDecision(read, firstWithPred, vNoCurrentWrites);
    check(noCurrent.m_eOutcome == CollectionAttributionStageOutcome::kConflict &&
              noCurrent.m_strCode == kCollectionAttributionStoreCodeStoredCurrentInvalid,
          "predecessor：current 损坏时失败关闭");
    check(vNoCurrentWrites.empty(), "predecessor：不追加写入");

    // 恢复合法 current，验证错误 predecessor 拒绝；正确 predecessor 通过。
    read.m_map[strCurrentKey] = sp::canonicalJson(
        Json{{"schema_version", 1},
             {"kind", "collection_attribution_current"},
             {"project_id", "project-1"},
             {"collection_task_id", hexText('a', 32)},
             {"episode_id", "episode-1"},
             {"record_id", "rec-1"},
             {"content_sha256", staged.m_strContentSha256},
             {"actor", "actor-1"},
             {"decided_at", "2026-10-18T00:00:00Z"}});
    CollectionAttributionStageRequest badPred = makeRequest("rec-2", "wrong-rec", "episode-1");
    std::vector<MetaState::RawWrite> vBadPredWrites;
    const CollectionAttributionStageResult badPredResult =
        stageCollectionAttributionDecision(read, badPred, vBadPredWrites);
    check(badPredResult.m_eOutcome == CollectionAttributionStageOutcome::kConflict &&
              badPredResult.m_strCode == kCollectionAttributionStoreCodePredecessorConflict,
          "predecessor：未精确指向 current 拒绝");
    check(vBadPredWrites.empty(), "predecessor：冲突不追加写入");

    CollectionAttributionStageRequest goodPred = makeRequest("rec-2", "rec-1", "episode-1");
    std::vector<MetaState::RawWrite> vGoodPredWrites;
    const CollectionAttributionStageResult goodPredResult =
        stageCollectionAttributionDecision(read, goodPred, vGoodPredWrites);
    check(goodPredResult.m_eOutcome == CollectionAttributionStageOutcome::kStored &&
              vGoodPredWrites.size() == 2,
          "predecessor：精确 current 后追加两条写入");
}

void testBoundedListing() {
    MemoryReadState read;
    stageToMemory(read, makeRequest("rec-1", "", "episode-1"));
    stageToMemory(read, makeRequest("rec-2", "rec-1", "episode-1"));
    stageToMemory(read, makeRequest("rec-3", "rec-2", "episode-1"));

    CollectionAttributionListRequest request;
    request.m_strProjectId = "project-1";
    request.m_strCollectionTaskId = hexText('a', 32);
    request.m_nLimit = 2;
    request.m_strAuthoritativeWatermark = "watermark-1";
    request.m_strIssuer = "issuer-1";
    const CollectionAttributionListPage first =
        listCollectionAttributionEvents(read, request);
    check(first.m_bOk && first.m_vEvents.size() == 2, "listing：声明 limit 生效");
    check(first.m_bHasMore && !first.m_strNextCursor.empty(),
          "listing：返回 cursor 与 has_more");
    check(first.m_strAuthoritativeWatermark == "watermark-1" && first.m_strIssuer == "issuer-1",
          "listing：使用 authoritative watermark 并回显 issuer");
    check(recordIdOf(first.m_vEvents[0]) == "rec-1" &&
              recordIdOf(first.m_vEvents[1]) == "rec-2",
          "listing：按稳定键序返回");

    request.m_strCursor = first.m_strNextCursor;
    request.m_strExpectedWatermark = first.m_strAuthoritativeWatermark;
    const CollectionAttributionListPage second =
        listCollectionAttributionEvents(read, request);
    check(second.m_bOk && second.m_vEvents.size() == 1 &&
              recordIdOf(second.m_vEvents[0]) == "rec-3",
          "listing：cursor 排他续扫不重复");
    check(!second.m_bHasMore && second.m_strNextCursor.empty(),
          "listing：末页不声称还有更多");

    // cursor 续扫必须绑定 expected watermark；authoritative 变化即 stale。
    request.m_strAuthoritativeWatermark = "watermark-2";
    const CollectionAttributionListPage stale =
        listCollectionAttributionEvents(read, request);
    check(!stale.m_bOk && stale.m_strCode == kCollectionAttributionStoreCodeWatermarkMismatch,
          "listing：authoritative 变化时 stale cursor 拒绝");
    request.m_strAuthoritativeWatermark = "watermark-1";
    request.m_strExpectedWatermark.clear();
    const CollectionAttributionListPage missing =
        listCollectionAttributionEvents(read, request);
    check(!missing.m_bOk &&
              missing.m_strCode == kCollectionAttributionStoreCodeWatermarkMissing,
          "listing：cursor 续扫缺少 expected watermark 拒绝");

    request.m_strCursor.clear();
    request.m_strExpectedWatermark.clear();
    request.m_nLimit = 0;
    check(!listCollectionAttributionEvents(read, request).m_bOk,
          "listing：limit=0 拒绝");
    request.m_nLimit = kCollectionAttributionStoreMaxPageEntries + 1;
    check(!listCollectionAttributionEvents(read, request).m_bOk,
          "listing：limit 超过声明上限拒绝");

    request.m_nLimit = 2;
    request.m_strCursor = "collection_attribution/event/other/";
    check(!listCollectionAttributionEvents(read, request).m_bOk,
          "listing：跨前缀 cursor 拒绝");
    request.m_strCursor =
        collectionAttributionEventKey("project-2", hexText('a', 32), "rec-1");
    check(!listCollectionAttributionEvents(read, request).m_bOk,
          "listing：跨 project/task cursor 拒绝");
}

void testHoldAndNoCreditStaging() {
    {
        MemoryReadState read;
        CollectionAttributionStageRequest request = makeRequest("rec-hold", "", "episode-hold");
        request.m_subject = makeReceiptSubject("episode-hold");
        request.m_optActualSnapshot.reset();
        request.m_review = CollectionAttributionReview{};
        request.m_review.m_eDecision = CollectionAttributionDecision::kHold;
        request.m_review.m_strReason = "waiting for evidence";
        request.m_decision = makeDecision(CollectionAttributionDecision::kHold);
        std::vector<MetaState::RawWrite> vWrites;
        const CollectionAttributionStageResult result =
            stageCollectionAttributionDecision(read, request, vWrites);
        check(result.m_eOutcome == CollectionAttributionStageOutcome::kStored &&
                  vWrites.size() == 2,
              "hold：可暂存且同批两条写入");
        check(result.m_jsEvent["review"]["decision"] == "hold" &&
                  result.m_jsEvent["review"]["credit_task_ref"].is_null() &&
                  result.m_jsEvent["actual"].is_null() &&
                  result.m_jsEvent["subject"]["kind"] == "receipt_item",
              "hold：无 actual/credit，未绑定 receipt 可暂存");
    }
    {
        MemoryReadState read;
        CollectionAttributionStageRequest request =
            makeRequest("rec-nocredit", "", "episode-nocredit");
        request.m_optActualSnapshot.reset();
        request.m_review = CollectionAttributionReview{};
        request.m_review.m_eDecision = CollectionAttributionDecision::kNoCredit;
        request.m_review.m_strReason = "binding conflict";
        request.m_decision = makeDecision(CollectionAttributionDecision::kNoCredit);
        std::vector<MetaState::RawWrite> vWrites;
        const CollectionAttributionStageResult result =
            stageCollectionAttributionDecision(read, request, vWrites);
        check(result.m_eOutcome == CollectionAttributionStageOutcome::kStored &&
                  result.m_jsEvent["review"]["decision"] == "no_credit" &&
                  result.m_jsEvent["review"]["credit_task_ref"].is_null() &&
                  result.m_jsEvent["actual"].is_null(),
              "no_credit：无 actual 可暂存且不计");
    }
}

void testInvalidStorageAndBadStoredRecord() {
    {
        MemoryReadState read;
        read.m_bFailGet = true;
        std::vector<MetaState::RawWrite> vWrites;
        const CollectionAttributionStageResult result = stageCollectionAttributionDecision(
            read, makeRequest("rec-1", "", "episode-1"), vWrites);
        check(result.m_eOutcome == CollectionAttributionStageOutcome::kStorageFailure &&
                  vWrites.empty(),
              "storage：读取失败不暂存");
    }
    {
        MemoryReadState read;
        read.m_bFailScan = true;
        CollectionAttributionListRequest request;
        request.m_strProjectId = "project-1";
        request.m_strCollectionTaskId = hexText('a', 32);
        request.m_nLimit = 10;
        request.m_strAuthoritativeWatermark = "watermark-1";
        request.m_strIssuer = "issuer-1";
        const CollectionAttributionListPage page =
            listCollectionAttributionEvents(read, request);
        check(!page.m_bOk && page.m_strCode == kCollectionAttributionStoreCodeStorageFailure,
              "storage：listing 失败不返回部分名单");
    }
    {
        MemoryReadState read;
        stageToMemory(read, makeRequest("rec-1", "", "episode-1"));
        read.m_map[collectionAttributionEventKey("project-1", hexText('a', 32), "rec-bad")] =
            "not-json";
        CollectionAttributionListRequest request;
        request.m_strProjectId = "project-1";
        request.m_strCollectionTaskId = hexText('a', 32);
        request.m_nLimit = 10;
        request.m_strAuthoritativeWatermark = "watermark-1";
        request.m_strIssuer = "issuer-1";
        const CollectionAttributionListPage page =
            listCollectionAttributionEvents(read, request);
        check(!page.m_bOk &&
                  page.m_strCode == kCollectionAttributionStoreCodeInvalidStoredRecord,
              "listing：坏事件整页失败，不跳过");
    }
    {
        MemoryReadState read;
        CollectionAttributionStageRequest request = makeRequest("rec-1", "", "episode-1");
        request.m_optActualSnapshot.reset();
        std::vector<MetaState::RawWrite> vWrites;
        const CollectionAttributionStageResult result =
            stageCollectionAttributionDecision(read, request, vWrites);
        check(result.m_eOutcome == CollectionAttributionStageOutcome::kInvalid &&
                  vWrites.empty(),
              "invalid：新 resolve 缺少 verified actual 拒绝");
    }
    {
        MemoryReadState read;
        CollectionAttributionStageRequest request = makeRequest("rec-1", "", "episode-1");
        request.m_review = CollectionAttributionReview{};
        request.m_review.m_eDecision = CollectionAttributionDecision::kHold;
        request.m_review.m_strReason = "hold with snapshot";
        request.m_decision = makeDecision(CollectionAttributionDecision::kHold);
        std::vector<MetaState::RawWrite> vWrites;
        const CollectionAttributionStageResult result =
            stageCollectionAttributionDecision(read, request, vWrites);
        check(result.m_eOutcome == CollectionAttributionStageOutcome::kInvalid &&
                  vWrites.empty(),
              "invalid：hold 不接受 actual snapshot");
    }
    {
        MemoryReadState read;
        CollectionAttributionStageRequest request = makeRequest("rec-1", "", "episode-1");
        request.m_subject = makeReceiptSubject("episode-1");
        request.m_subject.m_strItemSha256 = "bad";
        std::vector<MetaState::RawWrite> vWrites;
        const CollectionAttributionStageResult result =
            stageCollectionAttributionDecision(read, request, vWrites);
        check(result.m_eOutcome == CollectionAttributionStageOutcome::kInvalid &&
                  vWrites.empty(),
              "invalid：receipt item 身份缺稳定 item digest 拒绝");
    }
    {
        MemoryReadState read;
        CollectionAttributionStageRequest request = makeRequest("rec-1", "", "episode-1");
        request.m_decision.m_eRule = CollectionAttributionRule::kRejectedHold;
        request.m_decision.m_strCode = kCollectionAttributionCodeInvalidReview;
        std::vector<MetaState::RawWrite> vWrites;
        const CollectionAttributionStageResult result =
            stageCollectionAttributionDecision(read, request, vWrites);
        check(result.m_eOutcome == CollectionAttributionStageOutcome::kInvalid &&
                  vWrites.empty(),
              "invalid：非 accepted decision 拒绝");
    }
    {
        MemoryReadState read;
        CollectionAttributionStageRequest request = makeRequest("rec-1", "", "episode-1");
        request.m_decision = makeDecision(CollectionAttributionDecision::kNoCredit);
        std::vector<MetaState::RawWrite> vWrites;
        const CollectionAttributionStageResult result =
            stageCollectionAttributionDecision(read, request, vWrites);
        check(result.m_eOutcome == CollectionAttributionStageOutcome::kInvalid &&
                  vWrites.empty(),
              "invalid：decision 与 review 不一致拒绝");
    }
    {
        MemoryReadState read;
        CollectionAttributionStageRequest request = makeRequest("rec-1", "", "episode-1");
        request.m_strRecordId = "bad record";
        std::vector<MetaState::RawWrite> vWrites;
        check(stageCollectionAttributionDecision(read, request, vWrites).m_eOutcome ==
                  CollectionAttributionStageOutcome::kInvalid &&
                  vWrites.empty(),
              "invalid：非法 record_id 拒绝");
    }
}

}  // namespace

int main() {
    testStageReplayConflictAndPredecessor();
    testBoundedListing();
    testHoldAndNoCreditStaging();
    testInvalidStorageAndBadStoredRecord();

    std::cout << "采集归属差异持久化：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
