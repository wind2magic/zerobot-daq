/**
 * @file engine_lineage_report_ownership_unit.cpp
 * @brief 血缘报告 typed stage / owner 纯记录不变量单测。
 *
 * 只测 header-only 纯值函数：不启引擎、不写键、不读时钟或本地配置。记录使用仓库严格
 * JSON 解析器往返；不测 GC，也不把 owner 形状当成删除授权。
 */

#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/lineage_report_ownership.h"

using sp::Json;
using namespace sp::engine::lineage_report_ownership;

namespace {

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

std::string hex(char cChar, std::size_t nLength) {
    return std::string(nLength, cChar);
}

const std::string kProject = hex('f', 32);
const std::string kQueryId = hex('a', 32);
const std::string kBlobId = hex('b', 32);
const std::string kReportSha = hex('c', 64);
const std::string kChunkId = hex('d', 64);

BlockHold goodBlock() {
    BlockHold block;
    block.m_u32Index = 0;
    block.m_strChunkId = kChunkId;
    block.m_u64Length = 1024;
    block.m_u64Reservation = 9;
    block.m_vTargetReplicas = {"node-a", "node-b"};
    return block;
}

StageRecord goodStage() {
    StageRecord record;
    record.m_identity.m_strProjectId = kProject;
    record.m_identity.m_strQueryId = kQueryId;
    record.m_identity.m_strBlobId = kBlobId;
    record.m_identity.m_strReportSha256 = kReportSha;
    record.m_identity.m_u64SizeBytes = 1024;
    record.m_identity.m_u64Generation = 7;
    record.m_strState = kStageStateStaged;
    record.m_block = goodBlock();
    return record;
}

OwnerRecord goodOwner() {
    OwnerRecord record;
    record.m_strProjectId = kProject;
    record.m_strOwnerId = kQueryId;
    record.m_strBlobId = kBlobId;
    record.m_strReportSha256 = kReportSha;
    record.m_u64SizeBytes = 1024;
    record.m_u64Generation = 7;
    record.m_strState = kOwnerStateHeld;
    return record;
}

std::optional<StageRecord> decodeStage(const std::string &strRaw, std::string &strReason) {
    return decodeStageRecord(strRaw, &strReason);
}

std::optional<OwnerRecord> decodeOwner(const std::string &strRaw, std::string &strReason) {
    return decodeOwnerRecord(strRaw, &strReason);
}

void testKeys() {
    check(stageKey("abc") == std::string("lineage/report-stage/3:abc"),
          "stage 键使用长度前缀段");
    check(ownerKey("abc") == std::string("lineage/report-owner/3:abc"),
          "owner 键使用长度前缀段");
    check(stagingKey("proj/a") == std::string("lineage/report-staging/6:proj/a"),
          "staging 键使用长度前缀段");
}

void testStageRoundTripAndIdentity() {
    std::string strReason;
    const StageRecord record = goodStage();
    check(validateStageRecord(record, &strReason), "合法 stage 记录通过校验");
    check(record.m_block.m_strChunkId != record.m_identity.m_strReportSha256,
          "块字节摘要与报告逻辑摘要相互独立");

    const std::string strRaw = encodeStageRecord(record);
    check(!strRaw.empty(), "合法 stage 记录可编码");
    std::string strDecodeReason;
    const std::optional<StageRecord> optDecoded = decodeStage(strRaw, strDecodeReason);
    check(optDecoded.has_value(), "stage 记录严格解码成功: " + strDecodeReason);
    if (optDecoded.has_value()) {
        check(sameStageIdentity(optDecoded->m_identity, record.m_identity),
              "stage 六项身份往返不变");
        check(optDecoded->m_block.m_strChunkId == kChunkId,
              "块字节摘要往返不变");
        check(optDecoded->m_block.m_strChunkId != optDecoded->m_identity.m_strReportSha256,
              "两个摘要不被解码折叠");
        check(optDecoded->m_block.m_vTargetReplicas ==
                  std::vector<std::string>({"node-a", "node-b"}),
              "目标副本顺序与内容往返不变");
    }

    // - 首版不支持 `report-` 前缀：validate 与 decode 都必须拒绝。
    StageRecord prefixed = goodStage();
    prefixed.m_identity.m_strBlobId = "report-" + kBlobId;
    check(!validateStageRecord(prefixed, &strReason), "report- 前缀 blob 拒绝");
    check(encodeStageRecord(prefixed).empty(), "report- 前缀记录不接受编码");
    Json jsPrefixed = sp::parseJsonStrict(strRaw, "test stage");
    jsPrefixed["blob_id"] = "report-" + kBlobId;
    check(!decodeStage(sp::dumpJson(jsPrefixed), strDecodeReason).has_value(),
          "report- 前缀记录不接受解码");

    // - 布局/副本不参与身份；六项任一变化都不是同一身份。
    check(sameStageIdentity(record.m_identity, record.m_identity), "同一身份自反相等");
    StageIdentity changed = record.m_identity;
    changed.m_strProjectId = hex('0', 32);
    check(!sameStageIdentity(record.m_identity, changed), "project 变化不是同一身份");
    changed = record.m_identity;
    changed.m_strQueryId = hex('e', 32);
    check(!sameStageIdentity(record.m_identity, changed), "query 变化不是同一身份");
    changed = record.m_identity;
    changed.m_strBlobId = hex('e', 32);
    check(!sameStageIdentity(record.m_identity, changed), "blob 变化不是同一身份");
    changed = record.m_identity;
    changed.m_strReportSha256 = hex('e', 64);
    check(!sameStageIdentity(record.m_identity, changed), "报告摘要变化不是同一身份");
    changed = record.m_identity;
    changed.m_u64SizeBytes = 1025;
    check(!sameStageIdentity(record.m_identity, changed), "size 变化不是同一身份");
    changed = record.m_identity;
    changed.m_u64Generation = 8;
    check(!sameStageIdentity(record.m_identity, changed), "stage epoch 变化不是同一身份");

    // - owner 与 stage 六项对应，发布形状还要求 HELD。
    const OwnerRecord owner = goodOwner();
    check(ownerMatchesStageIdentity(owner, record.m_identity), "owner 与 stage 身份一致");
    check(ownerMatchesPublishedStage(owner, record.m_identity), "HELD owner 是发布形状");
    OwnerRecord ownerChanged = owner;
    ownerChanged.m_u64Generation = 8;
    check(!ownerMatchesStageIdentity(ownerChanged, record.m_identity),
          "owner generation 不同不匹配 stage");
}

void testStageRejections() {
    std::string strReason;
    StageRecord record = goodStage();
    record.m_identity.m_strProjectId.clear();
    check(!validateStageRecord(record, &strReason), "空 project 拒绝");
    check(strReason == "stage_project_invalid", "空 project 原因明确");

    record = goodStage();
    record.m_identity.m_strProjectId = "proj-a";
    check(!validateStageRecord(record, &strReason), "非 32hex project 拒绝");
    record = goodStage();
    record.m_identity.m_strProjectId = std::string(1, static_cast<char>(0xff));
    check(!validateStageRecord(record, &strReason), "非法 UTF-8 project 拒绝");
    record = goodStage();
    record.m_identity.m_strQueryId = hex('A', 32);
    check(!validateStageRecord(record, &strReason), "大写 query ID 拒绝");
    record = goodStage();
    record.m_identity.m_strBlobId = hex('b', 31);
    check(!validateStageRecord(record, &strReason), "短 blob ID 拒绝");
    record = goodStage();
    record.m_identity.m_strReportSha256 = hex('c', 63);
    check(!validateStageRecord(record, &strReason), "短报告摘要拒绝");
    record = goodStage();
    record.m_identity.m_u64SizeBytes = 0;
    check(!validateStageRecord(record, &strReason), "零大小拒绝");
    record = goodStage();
    record.m_identity.m_u64SizeBytes = kReportMaxBytes + 1;
    check(!validateStageRecord(record, &strReason), "超过 16MiB 拒绝");
    record = goodStage();
    record.m_identity.m_u64Generation = 0;
    check(!validateStageRecord(record, &strReason), "stage epoch 为 0 拒绝");
    record = goodStage();
    record.m_strState = "PUBLISHED";
    check(!validateStageRecord(record, &strReason), "非 STAGED 状态拒绝");

    record = goodStage();
    record.m_block.m_u32Index = 1;
    check(!validateStageRecord(record, &strReason), "块序号非 0 拒绝");
    record = goodStage();
    record.m_block.m_strChunkId = hex('D', 64);
    check(!validateStageRecord(record, &strReason), "大写块摘要拒绝");
    record = goodStage();
    record.m_block.m_u64Length = 0;
    check(!validateStageRecord(record, &strReason), "零长度块拒绝");
    record = goodStage();
    record.m_block.m_u64Length = 1025;
    check(!validateStageRecord(record, &strReason), "块长度与报告大小不同拒绝");
    record = goodStage();
    record.m_block.m_u64Reservation = 0;
    check(!validateStageRecord(record, &strReason), "缺少块预约代际拒绝");
    check(strReason == "block_reservation_invalid", "缺少预约代际原因明确");
    record = goodStage();
    record.m_block.m_vTargetReplicas.clear();
    check(!validateStageRecord(record, &strReason), "空目标副本拒绝");
    record = goodStage();
    record.m_block.m_vTargetReplicas = {"node-a", "node-a"};
    check(!validateStageRecord(record, &strReason), "重复目标副本拒绝");
    record = goodStage();
    record.m_block.m_vTargetReplicas.resize(kMaxReplicasPerBlock + 1, "node");
    check(!validateStageRecord(record, &strReason), "目标副本数超限拒绝");
    record = goodStage();
    record.m_block.m_vTargetReplicas = {""};
    check(!validateStageRecord(record, &strReason), "空副本 ID 拒绝");
    record = goodStage();
    record.m_block.m_vTargetReplicas = {std::string(1, static_cast<char>(0xff))};
    check(!validateStageRecord(record, &strReason), "非法 UTF-8 副本 ID 拒绝");
}

void testStageDecodeStrictness() {
    const std::string strRaw = encodeStageRecord(goodStage());
    const Json js = sp::parseJsonStrict(strRaw, "test stage");
    std::string strReason;

    Json jsUnknown = js;
    jsUnknown["unknown"] = true;
    check(!decodeStage(sp::dumpJson(jsUnknown), strReason).has_value(),
          "stage 未知字段拒绝");
    Json jsMissing = js;
    jsMissing.erase("generation");
    check(!decodeStage(sp::dumpJson(jsMissing), strReason).has_value(),
          "stage 缺必填字段拒绝");
    Json jsSchema = js;
    jsSchema["schema"] = 2;
    check(!decodeStage(sp::dumpJson(jsSchema), strReason).has_value(),
          "stage schema 不符拒绝");
    check(strReason == "stage_record_schema", "stage schema 原因明确");
    Json jsFloat = js;
    jsFloat["schema"] = 1.0;
    check(!decodeStage(sp::dumpJson(jsFloat), strReason).has_value(),
          "stage 浮点 schema 拒绝");
    Json jsNegative = js;
    jsNegative["size_bytes"] = -1;
    check(!decodeStage(sp::dumpJson(jsNegative), strReason).has_value(),
          "stage 负 size 拒绝");
    Json jsState = js;
    jsState["state"] = 1;
    check(!decodeStage(sp::dumpJson(jsState), strReason).has_value(),
          "stage 非字符串 state 拒绝");
    Json jsBlock = js;
    jsBlock["block"] = Json::array();
    check(!decodeStage(sp::dumpJson(jsBlock), strReason).has_value(),
          "stage block 非对象拒绝");
    Json jsBlockUnknown = js;
    jsBlockUnknown["block"]["unknown"] = true;
    check(!decodeStage(sp::dumpJson(jsBlockUnknown), strReason).has_value(),
          "stage block 未知字段拒绝");
    Json jsReplicas = js;
    jsReplicas["block"]["target_replicas"] = "node-a";
    check(!decodeStage(sp::dumpJson(jsReplicas), strReason).has_value(),
          "target_replicas 非数组拒绝");
    Json jsReplicaType = js;
    jsReplicaType["block"]["target_replicas"][0] = 1;
    check(!decodeStage(sp::dumpJson(jsReplicaType), strReason).has_value(),
          "副本非字符串拒绝");

    const std::string strTooLarge = std::string(kMaxStageRecordBytes + 1, 'x');
    check(!decodeStage(strTooLarge, strReason).has_value(), "stage 原始字节超限拒绝");
    check(strReason == "stage_record_too_large", "stage 超限原因明确");
    check(!decodeStage("{\"schema\":1,\"schema\":1}", strReason).has_value(),
          "stage 重复键拒绝");
    check(!decodeStage(strRaw + "x", strReason).has_value(), "stage 尾随内容拒绝");
}

void testOwnerShapeAndTransition() {
    std::string strReason;
    const OwnerRecord record = goodOwner();
    check(validateOwnerRecord(record, &strReason), "HELD owner 合法");
    check(!isProtectionOnlyAdoptedOwner(record), "普通 HELD 不是 adopted-only");
    check(!isGcCandidateShape(record), "HELD owner 不是 GC 候选形状");

    OwnerRecord adopted = record;
    adopted.m_bAdopted = true;
    check(validateOwnerRecord(adopted, &strReason), "adopted HELD owner 合法");
    check(isProtectionOnlyAdoptedOwner(adopted), "adopted HELD 是只保护形状");
    check(!isGcCandidateShape(adopted), "adopted HELD 永久不是 GC 候选");

    // - adopted 从 HELD 进入 PURGED 逻辑墓碑，仍 gc_eligible=false、永久保留字节。
    adopted.m_strState = kOwnerStatePurged;
    adopted.m_u64PurgedRevision = 3;
    check(validateOwnerRecord(adopted, &strReason), "adopted PURGED owner 合法");
    check(isProtectionOnlyAdoptedOwner(adopted), "adopted PURGED 仍是只保护形状");
    check(!isGcCandidateShape(adopted), "adopted PURGED 仍不是 GC 候选");
    const std::string strAdoptedRaw = encodeOwnerRecord(adopted);
    check(!strAdoptedRaw.empty(), "adopted PURGED owner 可编码");
    const std::optional<OwnerRecord> optAdopted = decodeOwner(strAdoptedRaw, strReason);
    check(optAdopted.has_value(), "adopted PURGED owner 可解码: " + strReason);
    if (optAdopted.has_value()) {
        check(optAdopted->m_strState == kOwnerStatePurged &&
                  !optAdopted->m_bGcEligible && optAdopted->m_u64PurgedRevision == 3,
              "adopted PURGED 的只保护字段往返不变");
    }
    adopted.m_bGcEligible = true;
    check(!validateOwnerRecord(adopted, &strReason), "adopted 且 gc_eligible 拒绝");

    OwnerRecord purged = record;
    purged.m_strState = kOwnerStatePurged;
    purged.m_bGcEligible = true;
    purged.m_u64PurgedRevision = 3;
    check(validateOwnerRecord(purged, &strReason), "PURGED gc_eligible owner 合法");
    check(isGcCandidateShape(purged), "PURGED eligible 非 adopted 是候选形状");
    purged.m_u64PurgedRevision = 0;
    check(!validateOwnerRecord(purged, &strReason), "PURGED 缺 revision 拒绝");
    purged = record;
    purged.m_strState = kOwnerStatePurged;
    purged.m_u64PurgedRevision = 3;
    purged.m_bGcEligible = false;
    check(validateOwnerRecord(purged, &strReason), "PURGED 非 eligible 仍可保留保护形状");
    check(!isGcCandidateShape(purged), "PURGED 非 eligible 不是 GC 候选");
    purged = record;
    purged.m_u64PurgedRevision = 1;
    check(!validateOwnerRecord(purged, &strReason), "HELD 携带 purged_revision 拒绝");
    purged = record;
    purged.m_bGcEligible = true;
    check(!validateOwnerRecord(purged, &strReason), "HELD 且 gc_eligible 拒绝");
    purged = record;
    purged.m_strState = "RETIRING";
    check(!validateOwnerRecord(purged, &strReason), "HELD/PURGED 之外状态拒绝");

    OwnerRecord mismatch = record;
    mismatch.m_u64Generation = 8;
    check(!ownerMatchesStageIdentity(mismatch, goodStage().m_identity),
          "owner generation 不同不匹配 stage");
    mismatch = record;
    mismatch.m_strOwnerId = hex('e', 32);
    check(!ownerMatchesStageIdentity(mismatch, goodStage().m_identity),
          "owner_id 不同不匹配 stage");
    mismatch = record;
    mismatch.m_strState = kOwnerStatePurged;
    mismatch.m_u64PurgedRevision = 1;
    check(ownerMatchesStageIdentity(mismatch, goodStage().m_identity),
          "身份匹配不要求 owner 是 HELD");
    check(!ownerMatchesPublishedStage(mismatch, goodStage().m_identity),
          "发布形状要求 owner 为 HELD");
}

void testOwnerDecodeStrictness() {
    const std::string strRaw = encodeOwnerRecord(goodOwner());
    const Json js = sp::parseJsonStrict(strRaw, "test owner");
    std::string strReason;

    Json jsUnknown = js;
    jsUnknown["unknown"] = true;
    check(!decodeOwner(sp::dumpJson(jsUnknown), strReason).has_value(),
          "owner 未知字段拒绝");
    Json jsMissing = js;
    jsMissing.erase("adopted");
    check(!decodeOwner(sp::dumpJson(jsMissing), strReason).has_value(),
          "owner 缺必填字段拒绝");
    Json jsKind = js;
    jsKind["owner_kind"] = "package";
    check(!decodeOwner(sp::dumpJson(jsKind), strReason).has_value(),
          "owner_kind 非 report 拒绝");
    Json jsSchema = js;
    jsSchema["schema"] = 2;
    check(!decodeOwner(sp::dumpJson(jsSchema), strReason).has_value(),
          "owner schema 不符拒绝");
    Json jsAdopted = js;
    jsAdopted["adopted"] = 1;
    check(!decodeOwner(sp::dumpJson(jsAdopted), strReason).has_value(),
          "owner adopted 非布尔拒绝");
    Json jsNegRevision = js;
    jsNegRevision["purged_revision"] = -1;
    check(!decodeOwner(sp::dumpJson(jsNegRevision), strReason).has_value(),
          "owner 负 revision 拒绝");
    Json jsPrefixed = js;
    jsPrefixed["blob_id"] = "report-" + kBlobId;
    check(!decodeOwner(sp::dumpJson(jsPrefixed), strReason).has_value(),
          "owner report- 前缀 blob 拒绝");

    const std::string strTooLarge = std::string(kMaxOwnerRecordBytes + 1, 'x');
    check(!decodeOwner(strTooLarge, strReason).has_value(), "owner 原始字节超限拒绝");
}

void testStagingAdmission() {
    StagingUsage usage;
    usage.m_u64Count = 3;
    usage.m_u64Bytes = 100;
    check(checkStagingAdmission(usage, 1024) == StagingAdmission::kAdmitted,
          "正常 staging 准入");
    check(checkStagingAdmission(usage, 0) == StagingAdmission::kReportTooLarge,
          "零字节报告拒绝");
    check(checkStagingAdmission(usage, kReportMaxBytes + 1) ==
              StagingAdmission::kReportTooLarge,
          "超过单报告上限拒绝");

    StagingUsage fullCount;
    fullCount.m_u64Count = kStagingMaxCountPerProject;
    check(checkStagingAdmission(fullCount, 1) == StagingAdmission::kCountExceeded,
          "staging 条数到上限拒绝");
    fullCount.m_u64Count = kStagingMaxCountPerProject - 1;
    check(checkStagingAdmission(fullCount, 1) == StagingAdmission::kAdmitted,
          "staging 条数未到上限允许");

    StagingUsage fullBytes;
    fullBytes.m_u64Bytes = kStagingMaxBytesPerProject - 1;
    check(checkStagingAdmission(fullBytes, 2) == StagingAdmission::kBytesExceeded,
          "staging 字节超限拒绝");
    check(checkStagingAdmission(fullBytes, 1) == StagingAdmission::kAdmitted,
          "staging 字节恰好用满允许");
    fullBytes.m_u64Bytes = kStagingMaxBytesPerProject;
    check(checkStagingAdmission(fullBytes, 1) == StagingAdmission::kBytesExceeded,
          "staging 已满拒绝");

    StagingUsage corrupt;
    corrupt.m_u64Bytes = std::numeric_limits<uint64_t>::max();
    check(checkStagingAdmission(corrupt, 1) == StagingAdmission::kBytesExceeded,
          "巨大 staging 字节计数拒绝且不回绕");
    corrupt = StagingUsage();
    corrupt.m_u64Count = std::numeric_limits<uint64_t>::max();
    check(checkStagingAdmission(corrupt, 1) == StagingAdmission::kCountExceeded,
          "巨大 staging 条数计数拒绝");
}

}  // namespace

int main() {
    testKeys();
    testStageRoundTripAndIdentity();
    testStageRejections();
    testStageDecodeStrictness();
    testOwnerShapeAndTransition();
    testOwnerDecodeStrictness();
    testStagingAdmission();
    if (g_nFailures != 0) {
        std::cerr << g_nFailures << "/" << g_nChecks << " checks failed\n";
        return 1;
    }
    std::cout << "engine_lineage_report_ownership_unit: " << g_nChecks << " checks passed\n";
    return 0;
}
