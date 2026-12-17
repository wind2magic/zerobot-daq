// 标注工作台状态机：提交、认领、评审、工作区与清单路径（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"
#include "engine/ai_config.h"
#include "engine/engine_internal.h"
#include "engine/ai_task_store.h"
#include "engine/lineage.h"
#include "engine/lineage_store.h"
#include "engine/workflow.h"


// Raft apply 必须是日志的纯函数。把**同一条命令日志**分别投喂给两个独立
// 状态机实例（各自 RocksDB 根），落盘结果必须逐字段一致。回归的缺陷是
// applySubmitAnnotationEpisode 曾在 apply 内读本机时钟（created_at）与取随机数
// （submission_id）：多节点下各副本落盘不同，failover 后同键重放拿到的
// submission_id 也与首次响应不一致。
// cv26 标注提交血缘 outbox：Leader 从正式 JSONL 提取紧凑配方；apply 在分配实际版本/
// Manifest/父版本后组装 platform_annotation 事实并与业务写同批落 outbox。验证：
//   - 同批：直接 apply 后 outbox 已有事实（尚未 drain）；
//   - 实际版本/摘要/父版本：连续两个 episode 得到 v2/v3，v3 的 expected_parent 为 2；
//   - 失败不留半状态：功能启用但缺配方 -> invalid_annotation，无新版本/无 outbox；
//   - 非血缘业务不变：功能关闭时无配方提交照常成功且不写 outbox；
//   - 最终 drain：API 成功提交后排空既有 outbox 并登记事实/确认条目。
void testAnnotationSubmitLineageOutbox(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-lin-outbox";
    const std::string strPackageId(32, 'b');
    const std::string strCreatedAt = "2026-11-30T00:00:00Z";
    const std::string strPublishedAt = "2026-11-30T00:00:01Z";
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const std::string strRawPath = "ds/meta/info.json";

    fs::remove_all(pathRoot / "annotation-lineage-outbox");
    sp::Config config = makeEngineConfig(pathRoot / "annotation-lineage-outbox");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "标注血缘 outbox：引擎启动");
    waitEngineLeader(engine, "标注血缘 outbox");
    MetaState *pMeta = metaStateForTest(engine);

    const sp::Json jsRawEntries = sp::Json::array(
        {{{"path", strRawPath}, {"role", "raw"}, {"blob_id", std::string(32, 'c')}}});
    const std::string strRawDigest = sp::rawMappingDigest(jsRawEntries);
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodePutPackageMeta(
                                      strPackageId,
                                      sp::dumpJson({{"package_id", strPackageId},
                                                    {"project_id", strProject},
                                                    {"next_version", 2},
                                                    {"latest_version", 1},
                                                    {"created_at", strCreatedAt}}))),
              "血缘 outbox pkg")
              .value("ok", false),
          "标注血缘 outbox：包记录");
    check(sp::parseJsonStrict(
              applyCommandForTest(
                  engine,
                  cmd::encodePutPackageVersion(
                      strPackageId, 1,
                      sp::dumpJson({{"package_id", strPackageId},
                                    {"version", 1},
                                    {"state", "PUBLISHED"},
                                    {"created_at", strCreatedAt},
                                    {"published_at", strCreatedAt},
                                    {"manifest", {{"metadata", sp::Json::object()},
                                                  {"entries", jsRawEntries}}}}))),
              "血缘 outbox ver")
              .value("ok", true),
          "标注血缘 outbox：发布版本 1");

    const auto fnLeaseDigest = [](uint64_t u64Episode) {
        return sp::tokenDigest("lease-lin-" + std::to_string(u64Episode));
    };
    const auto fnSeedEpisode = [&](uint64_t u64Episode) {
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = strProject;
        episode.m_strPackageId = strPackageId;
        episode.m_u64EpisodeIndex = u64Episode;
        episode.m_u64PublishedVersion = 1;
        episode.m_u64DraftRevision = 0;
        episode.m_strLeaseUserId = "user-lin-outbox";
        episode.m_strLeaseTokenDigest = fnLeaseDigest(u64Episode);
        episode.i64LeaseExpiresMs = i64NowMs + 3600000;
        episode.m_strDraftJson = "[]";
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                keyAnnotationEpisode(strProject, strPackageId, u64Episode),
                                encodeAnnotationEpisode(episode)),
              "标注血缘 outbox：写 episode " + std::to_string(u64Episode));
    };
    const auto fnJsonl = [](uint64_t u64Episode) {
        return std::string("{\"schema_version\":2,\"record\":\"episode\",\"episode_index\":") +
               std::to_string(u64Episode) +
               ",\"instruction\":null,\"outcome\":null}\n";
    };
    const auto fnSeedBlob = [&](const std::string &strBlobId, const std::string &strJsonl) {
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = strProject;
        object.m_u64Size = strJsonl.size();
        object.m_u64Version = 1;
        object.m_strSha256 = sp::sha256Hex(strJsonl);
        object.m_eState = ObjectState::kCommitted;
        object.i64CreatedAtMs = i64NowMs;
        check(pMeta->putObject(object), "标注血缘 outbox：写 Blob " + strBlobId);
    };
    const auto fnSubmitCommand = [&](uint64_t u64Episode, const std::string &strBlobId,
                                     const std::string &strJsonl, const std::string &strIdemKey,
                                     bool bRecipe) {
        sp::Json js = sp::parseJsonStrict(
            cmd::encodeSubmitAnnotationEpisode(
                strProject, strPackageId, u64Episode, fnLeaseDigest(u64Episode), 0, 1, 0, "",
                sp::annotationJsonlPath("annotation/v2/", u64Episode), "", "",
                "user-lin-outbox", strBlobId, strJsonl.size(), sp::sha256Hex(strJsonl),
                strPublishedAt, strCreatedAt, std::string(32, '1' + static_cast<char>(u64Episode)),
                10000, strIdemKey, "fp-" + strIdemKey, i64NowMs, i64NowMs),
            "lineage submit command");
        js["cv"] = cmd::kStateConsistencyCommandVersion;
        if (bRecipe) {
            js["lineage_recipe"] = sp::Json{{"episode_index", u64Episode}, {"line", 1}};
        }
        return sp::dumpJson(js);
    };
    const std::string strOutboxPrefix =
        "lineage/outbox/" + encodeSegment(strProject) + "/";
    const auto fnOutbox = [&]() {
        std::vector<std::pair<std::string, sp::Json>> vOut;
        for (const auto &entry : pMeta->scanGenericWithKeys(MetaState::cfMeta(), strOutboxPrefix)) {
            try {
                vOut.emplace_back(entry.m_strKey,
                                  sp::parseJsonStrict(entry.m_strValue, "outbox entry"));
            } catch (const std::exception &) {
            }
        }
        return vOut;
    };

    lineage::LineageStore lineageStore(*pMeta);
    uint64_t u64FeatureRevision = 0;
    check(lineageStore.writeFeature(true, 0, u64FeatureRevision) && u64FeatureRevision == 1,
          "标注血缘 outbox：启用血缘功能");

    // 1) episode 0 提交：v2 与 outbox 同批；事实使用实际版本/摘要/行号。
    fnSeedEpisode(0);
    const std::string strJsonl0 = fnJsonl(0);
    const std::string strBlob0(32, 'd');
    fnSeedBlob(strBlob0, strJsonl0);
    const sp::Json jsSubmit0 = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            fnSubmitCommand(0, strBlob0, strJsonl0, "idem-lin-0", true)),
        "lineage submit 0");
    check(jsSubmit0.value("ok", false), "标注血缘 outbox：episode 0 提交成功");
    const sp::Json jsResp0 = jsSubmit0.value("response", sp::Json::object());
    check(jsResp0.value("version", 0ULL) == 2ULL,
          "标注血缘 outbox：episode 0 分配版本 2");
    const std::string strManifest0 = jsResp0.value("manifest_digest", std::string());
    auto vOutbox0 = fnOutbox();
    check(vOutbox0.size() == 1, "标注血缘 outbox：episode 0 同批写出一条 outbox");
    if (vOutbox0.size() == 1) {
        const sp::Json &jsEntry = vOutbox0[0].second;
        const sp::Json &jsFact = jsEntry.value("fact", sp::Json::object());
        const std::string strOutboxId = jsEntry.value("outbox_id", std::string());
        check(strOutboxId.size() == 32 &&
                  strOutboxId == sp::sha256Hex(sp::canonicalJson(jsFact)).substr(0, 32) &&
                  vOutbox0[0].first == strOutboxPrefix + strOutboxId,
              "标注血缘 outbox：键与 outbox_id 由事实摘要派生");
        check(jsFact.value("record_type", "") == "platform_annotation" &&
                  jsFact["subject"].value("version", 0ULL) == 2ULL &&
                  jsFact["subject"].value("episode_index", 0ULL) == 0ULL &&
                  jsFact["subject"].value("digest", std::string()) == sp::sha256Hex(strJsonl0) &&
                  jsFact["source_ref"].value("manifest_digest", std::string()) == strManifest0 &&
                  jsFact["source"]["locator"].value("value", 0ULL) == 1ULL,
              "标注血缘 outbox：事实使用实际分配版本/摘要与 JSONL 行号");
        std::string strFactError;
        check(lineage::validateNativeFact(jsFact, strFactError),
              "标注血缘 outbox：事实通过 native_fact 校验");
    }

    // 2) episode 1 提交：v3 的 expected_parent 是实际父版本 2，outbox 第二条指向 v3。
    fnSeedEpisode(1);
    const std::string strJsonl1 = fnJsonl(1);
    const std::string strBlob1(32, 'e');
    fnSeedBlob(strBlob1, strJsonl1);
    const sp::Json jsSubmit1 = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            fnSubmitCommand(1, strBlob1, strJsonl1, "idem-lin-1", true)),
        "lineage submit 1");
    check(jsSubmit1.value("ok", false), "标注血缘 outbox：episode 1 提交成功");
    const sp::Json jsResp1 = jsSubmit1.value("response", sp::Json::object());
    check(jsResp1.value("version", 0ULL) == 3ULL,
          "标注血缘 outbox：episode 1 分配版本 3");
    const auto optVersion3 = pMeta->getPackageVersion(strPackageId, 3);
    check(optVersion3.has_value() &&
              sp::parseJsonStrict(*optVersion3, "version 3").value("expected_parent_version", 0ULL) ==
                  2ULL,
          "标注血缘 outbox：v3 的父版本是实际发布头 2");
    const auto vOutbox1 = fnOutbox();
    check(vOutbox1.size() == 2, "标注血缘 outbox：两个 episode 各一条 outbox");
    bool bEpisode1Fact = false;
    for (const auto &item : vOutbox1) {
        const sp::Json &jsFact = item.second.value("fact", sp::Json::object());
        if (jsFact["subject"].value("episode_index", ~uint64_t{0}) == 1ULL) {
            bEpisode1Fact = jsFact["subject"].value("version", 0ULL) == 3ULL &&
                            jsFact["source_ref"].value("manifest_digest", std::string()) ==
                                jsResp1.value("manifest_digest", std::string());
        }
    }
    check(bEpisode1Fact, "标注血缘 outbox：episode 1 事实指向实际版本 3 与摘要");

    // 3) 功能启用但缺配方：确定性拒绝，不产生版本 4/outbox，旧状态不动。
    fnSeedEpisode(2);
    const std::string strJsonl2 = fnJsonl(2);
    const std::string strBlob2(32, 'f');
    fnSeedBlob(strBlob2, strJsonl2);
    const sp::Json jsMissingRecipe = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            fnSubmitCommand(2, strBlob2, strJsonl2, "idem-lin-2", false)),
        "lineage submit missing recipe");
    check(jsMissingRecipe.value("code", "") == "invalid_annotation" &&
              !jsMissingRecipe.value("ok", true),
          "标注血缘 outbox：启用功能时缺配方被拒（" +
              jsMissingRecipe.value("message", std::string()) + "）");
    check(!pMeta->getPackageVersion(strPackageId, 4).has_value() &&
              fnOutbox().size() == 2 &&
              pMeta->getPackageMeta(strPackageId).has_value() &&
              sp::parseJsonStrict(*pMeta->getPackageMeta(strPackageId), "pkg after fail")
                      .value("latest_version", 0ULL) == 3ULL,
          "标注血缘 outbox：缺配方失败不留下新版本/outbox/发布头推进");

    // 4) 功能关闭：非血缘业务不变，cv26 提交无配方照常成功且不写 outbox。
    uint64_t u64FeatureOffRevision = 0;
    check(lineageStore.writeFeature(false, u64FeatureRevision, u64FeatureOffRevision) &&
              u64FeatureOffRevision == 2,
          "标注血缘 outbox：关闭血缘功能");
    fnSeedEpisode(3);
    const std::string strJsonl3 = fnJsonl(3);
    const std::string strBlob3(32, '1');
    fnSeedBlob(strBlob3, strJsonl3);
    const sp::Json jsDisabled = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            fnSubmitCommand(3, strBlob3, strJsonl3, "idem-lin-3", false)),
        "lineage submit disabled");
    check(jsDisabled.value("ok", false) &&
              jsDisabled.value("response", sp::Json::object()).value("version", 0ULL) == 4ULL &&
              fnOutbox().size() == 2,
          "标注血缘 outbox：功能关闭时提交照常成功且不写 outbox");

    // 5) 重新启用后走 API 提交，成功后立即 drain 既有 outbox：事实登记、条目确认。
    uint64_t u64FeatureOnRevision = 0;
    check(lineageStore.writeFeature(true, u64FeatureOffRevision, u64FeatureOnRevision) &&
              u64FeatureOnRevision == 3,
          "标注血缘 outbox：重新启用血缘功能");
    AnnotationWorkspaceRecord workspace;
    workspace.m_strProjectId = strProject;
    workspace.m_strPackageId = strPackageId;
    workspace.m_u64SourceVersion = 1;
    workspace.m_strRawDigest = strRawDigest;
    workspace.m_strPrepState = "READY";
    workspace.i64UpdatedAtMs = i64NowMs;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProject, strPackageId),
                            encodeAnnotationWorkspace(workspace)),
          "标注血缘 outbox：工作区 READY");
    const EngineResult resApi = engine.annotationSubmit(
        strProject, strPackageId, 2, "lease-lin-2", 0, 1, "idem-lin-api-2", sp::Json::object(),
        "user-lin-outbox", sp::Json{{"session_digest", ""}});
    check(resApi.m_nStatus == 201,
          "标注血缘 outbox：API 提交 201（实际 " + std::to_string(resApi.m_nStatus) + " " +
              resApi.m_jsBody.dump() + "）");
    check(resApi.m_jsBody.value("version", 0ULL) == 5ULL,
          "标注血缘 outbox：API 提交分配版本 5");
    const auto vOutboxAfterDrain = fnOutbox();
    check(vOutboxAfterDrain.size() == 3,
          "标注血缘 outbox：drain 后仍是三条待确认条目（episode 3 无血缘）");
    bool bAllAcked = !vOutboxAfterDrain.empty();
    for (const auto &item : vOutboxAfterDrain) {
        if (!item.second.value("acked", false)) {
            bAllAcked = false;
        }
    }
    check(bAllAcked, "标注血缘 outbox：API 成功后既有 outbox 已全部确认");
    if (vOutbox0.size() == 1) {
        const sp::Json &jsFact0 = vOutbox0[0].second.value("fact", sp::Json::object());
        const std::string strNativeId0 = jsFact0.value("native_id", std::string());
        std::vector<sp::Json> vFacts;
        bool bFound0 = false;
        if (lineageStore.listFacts(strProject, vFacts)) {
            for (const sp::Json &jsFact : vFacts) {
                if (jsFact.value("record_id", std::string()) == strNativeId0) {
                    bFound0 = true;
                }
            }
        }
        check(bFound0, "标注血缘 outbox：drain 后 episode 0 事实已登记");
    }
    check(pMeta->maxCommandVersion() >= cmd::kStateConsistencyCommandVersion,
          "标注血缘 outbox：提交使用 cv26 水位");
    engine.stop();
}

void testAnnotationSubmitDeterminism(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-det";
    const std::string strPackageId = "pkg-det";
    const std::string strBlobId = "blob-det";
    const std::string strJsonl = "[{\"label\":\"a\"}]\n";
    const std::string strBlobSha = sp::sha256Hex(strJsonl);
    const std::string strCreatedAt = "2026-10-08T05:00:00Z";
    const std::string strPublishedAt = "2026-10-08T05:00:01Z";
    const std::string strSubmissionId = "0123456789abcdef0123456789abcdef";
    const std::string strLeaseDigest = sp::sha256Hex("lease-token-det");
    const uint64_t u64DraftRevision = 3;
    const int64_t i64NowMs = 1780000000000;

    // 包元数据：next_version=1 / latest_version=0（尚无发布版本，提交直接产出第 1 版）。
    const std::string strPackageJson =
        sp::dumpJson({{"package_id", strPackageId},
                      {"project_id", strProject},
                      {"next_version", 1},
                      {"latest_version", 0},
                      {"created_at", strCreatedAt}});

    ChunkRecord chunk;
    chunk.m_strChunkId = strBlobSha;
    chunk.m_u64Length = strJsonl.size();
    chunk.m_strSha256 = strBlobSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    chunk.m_i64CreatedAtMs = i64NowMs;

    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = strProject;
    object.m_u64Size = strJsonl.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strBlobSha;
    object.m_vChunks = {{0, strBlobSha, strJsonl.size()}};
    object.i64CreatedAtMs = i64NowMs;

    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 0;
    episode.m_u64DraftRevision = u64DraftRevision;
    episode.m_strDraftJson = "[]";

    // 同一条日志：块 → 对象 → 包 → 领取 episode → 提交标注。
    std::vector<std::string> vLog;
    vLog.push_back(cmd::encodePutChunk(chunk));
    vLog.push_back(cmd::encodePutObject(object));
    vLog.push_back(cmd::encodePutPackageMeta(strPackageId, strPackageJson));
    vLog.push_back(cmd::encodeClaimAnnotationEpisode(strProject, strPackageId, 0, "user-det",
                                                     strLeaseDigest, i64NowMs + 90000, i64NowMs,
                                                     encodeAnnotationEpisode(episode)));
    vLog.push_back(cmd::encodeSubmitAnnotationEpisode(
        strProject, strPackageId, 0, strLeaseDigest, u64DraftRevision, 0, 0, "",
        "annotations/episode_000000.jsonl", "", "", "", strBlobId, strJsonl.size(),
        strBlobSha,
        strPublishedAt,
        strCreatedAt, strSubmissionId, 10000, "det-idem-1", "fp-det-1", i64NowMs, i64NowMs));

    struct Snapshot {
        std::string m_strSubmit;
        std::string m_strReplay;
        std::string m_strVersion;
    };
    auto applyLog = [&](const fs::path &pathEngine) {
        Snapshot snap;
        fs::remove_all(pathEngine);
        sp::Config config = makeEngineConfig(pathEngine);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        {
            DistributedEngine engine(config);
            check(engine.start(), "确定性重放：引擎启动");
            std::vector<std::string> vResults;
            for (const std::string &strCmd : vLog) {
                vResults.push_back(sp::engine::applyCommandForTest(engine, strCmd));
            }
            check(sp::parseJsonStrict(vResults[vResults.size() - 2], "claim").value("ok", false),
                  "确定性重放：episode 领取成功");
            check(sp::parseJsonStrict(vResults.back(), "submit").value("ok", false),
                  "确定性重放：提交成功");
            snap.m_strSubmit = vResults.back();
            snap.m_strReplay = sp::engine::applyCommandForTest(engine, vLog.back());
            const EngineResult resVersion = engine.getVersion(strProject, strPackageId, 1);
            check(resVersion.m_nStatus == 200, "确定性重放：读回提交产出的版本");
            snap.m_strVersion = sp::dumpJson(resVersion.m_jsBody);
        }
        return snap;
    };
    const Snapshot snapA = applyLog(pathRoot / "det-node-a");
    const Snapshot snapB = applyLog(pathRoot / "det-node-b");

    check(snapA.m_strSubmit == snapB.m_strSubmit, "同一日志的提交结果在两实例上一致");
    check(snapA.m_strVersion == snapB.m_strVersion, "同一日志的版本记录在两实例上一致");
    check(snapA.m_strReplay == snapA.m_strSubmit, "同键重放返回首次提交结果");
    // 时间戳与提交 ID 必须来自命令，而不是本节点的时钟/随机数。
    const sp::Json jsSubmit = sp::parseJsonStrict(snapA.m_strSubmit, "det submit");
    const sp::Json jsResponse = jsSubmit.value("response", sp::Json::object());
    check(jsResponse.value("submission_id", std::string()) == strSubmissionId,
          "submission_id 来自命令（apply 内不取随机数）");
    check(jsResponse.value("published_at", std::string()) == strPublishedAt,
          "published_at 来自命令");
    const sp::Json jsVersion = sp::parseJsonStrict(snapA.m_strVersion, "det version");
    check(jsVersion.value("created_at", std::string()) == strCreatedAt,
          "created_at 来自命令（apply 内不读时钟）");
    check(jsVersion.value("version", 0ULL) == 1ULL, "提交产出第 1 版");
}

// 提交标注必须在读取幂等结果/草稿与写 Blob 之前拒绝空用户身份（与 claim/
// review 对齐）。空身份只可能来自进程内调用（HTTP 认证层不会传空），因此判定只看入参：
// 它不改变任何状态机重放结果，合法身份的幂等重放照旧。
void testAnnotationSubmitRejectsEmptyIdentity(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "submit-empty-id");
    DistributedEngine engine(makeEngineConfig(pathRoot / "submit-empty-id"));
    check(engine.start(), "空身份提交：引擎启动");
    const EngineResult resEmpty = engine.annotationSubmit(
        "proj-empty-id", "pkg-empty-id", 0, std::string(), 0, 0, "idem-empty-id",
        sp::Json::object(), std::string());
    check(resEmpty.m_nStatus == 403, "空用户身份的提交被拒绝（403，不是工作区/幂等错误）");
    check(resEmpty.m_jsBody["error"].value("code", std::string()) == "forbidden",
          "空用户身份的错误码是 forbidden");
}

// ---- 并发/一致性缺陷回归（2026-10-08） ----

// 缺陷 1：claim 用 Leader 读到的旧快照整体写回，会覆盖并发的草稿保存/提交
// （草稿复活、published_version 回退）。§4.4 要求条件更新：只有快照与状态机
// 当前值一致时才采纳它。
void testAnnotationClaimConditionalUpdate(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-claimcas";
    const std::string strPackageId = "pkg-claimcas";
    const std::string strUserId = "user-claimcas";
    const std::string strDigest = sp::sha256Hex("lease-token-claimcas");
    const int64_t i64NowMs = 1780000000000;

    fs::remove_all(pathRoot / "claim-cas");
    DistributedEngine engine(makeEngineConfig(pathRoot / "claim-cas"));
    check(engine.start(), "claim 条件更新：引擎启动");

    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64DraftRevision = 0;
    episode.m_strDraftJson = "[\"d1\"]";

    // 同一条领取命令（快照 = 草稿 d1 / revision 0）重放两次：第一次建立记录，
    // 第二次模拟"Leader 回写晚于并发草稿保存"。
    const std::string strClaim = cmd::encodeClaimAnnotationEpisode(
        strProject, strPackageId, 0, strUserId, strDigest, i64NowMs + 90000, i64NowMs,
        encodeAnnotationEpisode(episode));
    const sp::Json jsFirst = sp::parseJsonStrict(applyCommandForTest(engine, strClaim), "claim1");
    check(jsFirst.value("ok", false), "首次领取成功");

    const sp::Json jsDraft = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutAnnotationDraft(strProject, strPackageId, 0,
                                                                  strDigest, 0, "[\"d2\"]", "",
                                                                  i64NowMs + 1000)),
        "draft");
    check(jsDraft.value("ok", false), "并发保存草稿成功（revision 0→1）");

    const sp::Json jsReplay = sp::parseJsonStrict(applyCommandForTest(engine, strClaim), "claim2");
    check(jsReplay.value("ok", false), "过期快照的领取仍然成功（只更新租约）");
    const auto optStored = decodeAnnotationEpisode(
        jsReplay.value("response", sp::Json::object()).value("episode_json", "{}"));
    check(optStored.has_value(), "领取响应带回 episode_json");
    if (optStored.has_value()) {
        check(optStored->m_strDraftJson == "[\"d2\"]", "claim 不覆盖并发保存的草稿（不复活旧草稿）");
        check(optStored->m_u64DraftRevision == 1, "claim 不回退 draft_revision");
        check(optStored->m_u64PublishedVersion == 0, "claim 不回退 published_version");
        check(optStored->m_strLeaseTokenDigest == strDigest, "claim 仍然更新了租约令牌");
    }
}

// 缺陷 2：工作区状态更新没有 CAS（m_u64PrepRevision 恒为 1，GET 还会触发懒推进写），
// 并发读可以把 READY 写回 RUNNING。这里验证 apply 侧的条件更新守卫。
void testAnnotationWorkspaceCasGuard(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-wscas";
    const std::string strPackageId = "pkg-wscas";
    const std::string strDigest = "raw-digest-wscas";
    const int64_t i64NowMs = 1780000000000;

    fs::remove_all(pathRoot / "ws-cas");
    DistributedEngine engine(makeEngineConfig(pathRoot / "ws-cas"));
    check(engine.start(), "工作区 CAS：引擎启动");

    AnnotationWorkspaceRecord workspace;
    workspace.m_strProjectId = strProject;
    workspace.m_strPackageId = strPackageId;
    workspace.m_strRawDigest = strDigest;
    workspace.m_strPrepState = "QUEUED";
    workspace.m_strTaskId = "task-wscas";
    workspace.m_u64PrepRevision = 3;  // 第 3 次转换尝试
    workspace.i64UpdatedAtMs = i64NowMs;

    const std::string strPrepare =
        sp::dumpJson({{"op", "prepare_annotation"},
                      {"project_id", strProject},
                      {"package_id", strPackageId},
                      {"task_id", "task-wscas"},
                      {"task_json", sp::dumpJson({{"task_id", "task-wscas"}, {"state", "QUEUED"}})},
                      {"workspace_json", encodeAnnotationWorkspace(workspace)},
                      {"raw_digest", strDigest},
                      {"idempotency_key", ""},
                      {"idempotency_response", "{}"}});
    check(sp::parseJsonStrict(applyCommandForTest(engine, strPrepare), "prepare").value("ok", false),
          "准备工作区建立（prep_revision=3）");

    const auto writeWorkspace = [&](const AnnotationWorkspaceRecord &record,
                                    uint64_t u64ExpectedRevision) {
        return sp::parseJsonStrict(
            applyCommandForTest(engine,
                                cmd::encodePutAnnotationWorkspace(
                                    strProject, strPackageId, encodeAnnotationWorkspace(record),
                                    strDigest, u64ExpectedRevision)),
            "put_annotation_workspace");
    };
    const auto workspaceState = [&]() {
        const auto optWorkspace = decodeAnnotationWorkspace(
            annotationWorkspaceForTest(engine, strProject, strPackageId));
        return optWorkspace.has_value() ? optWorkspace->m_strPrepState : std::string("?");
    };

    AnnotationWorkspaceRecord running = workspace;
    running.m_strPrepState = "RUNNING";
    check(writeWorkspace(running, 3).value("ok", false), "同 revision 内 QUEUED→RUNNING 接受");

    AnnotationWorkspaceRecord failed = running;
    failed.m_strPrepState = "FAILED";
    failed.m_strError = "预览转换失败";
    check(writeWorkspace(failed, 3).value("ok", false), "同 revision 内 RUNNING→FAILED 接受");
    check(workspaceState() == "FAILED", "工作区已 FAILED");

    // FAILED 之后的新一次尝试：revision+1 允许回到 QUEUED（否则"重试准备"永远不能进行）。
    AnnotationWorkspaceRecord attempt2 = failed;
    attempt2.m_strPrepState = "QUEUED";
    attempt2.m_u64PrepRevision = 4;
    attempt2.m_strTaskId = "task-wscas-2";
    attempt2.m_strError.clear();
    check(writeWorkspace(attempt2, 4).value("ok", false), "FAILED 后新尝试（revision+1）允许回到 QUEUED");

    AnnotationWorkspaceRecord running2 = attempt2;
    running2.m_strPrepState = "RUNNING";
    check(writeWorkspace(running2, 4).value("ok", false), "第 4 次尝试 RUNNING 接受");

    AnnotationWorkspaceRecord ready = running2;
    ready.m_strPrepState = "READY";
    ready.m_strPreviewPackageId = "pkg-preview-wscas";
    ready.m_u64PreviewVersion = 1;
    ready.m_nProgress = 100;
    check(writeWorkspace(ready, 4).value("ok", false), "同 revision 内 RUNNING→READY 接受");
    check(workspaceState() == "READY", "工作区已 READY");

    // 并发 GET 拿到的旧快照（RUNNING，同 revision）晚到：必须拒绝。
    const sp::Json jsStale = writeWorkspace(running2, 4);
    check(!jsStale.value("ok", false), "过期 GET 的 RUNNING 回写被拒绝");
    check(jsStale.value("code", std::string()) == "invalid_state", "拒绝码是 invalid_state");
    check(workspaceState() == "READY", "工作区仍是 READY（没有被写回 RUNNING）");

    // 更旧 revision 的快照同样被拒。
    check(!writeWorkspace(ready, 3).value("ok", false), "更旧 prep_revision 的快照被拒绝");

    // raw 指纹冻结仍然生效（原有约束未被破坏）。
    AnnotationWorkspaceRecord otherDigest = ready;
    const sp::Json jsDigest = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodePutAnnotationWorkspace(strProject, strPackageId,
                                                              encodeAnnotationWorkspace(otherDigest),
                                                              "another-digest", 4)),
        "digest");
    check(!jsDigest.value("ok", false), "raw 指纹不一致仍被拒绝");
}

// B5-6.1-07（决策设计 D1）：`setManifest` 入口必须调用路径校验，并按 D1 的错误码区分。
// 判据（决策设计 §4「路径」行）：非法单路径 400 `invalid_path`、类型错误 400
// `invalid_request`、完全重复与非相邻前缀冲突 422 `invalid_manifest`；拒绝不写入；
// 合法中文/大小写不同路径原样保留。
// 判别性：撤销 setManifest 里的校验调用后，前四条断言都会退化成 200/409（本用例失败）。
void testManifestPathEntryValidation(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-pathcheck";
    const std::string strPackageId = "pkg-pathcheck";

    // 私有用例根：入口校验用例必须自带干净根（否则上一轮的幂等记录会让 createUpload
    // 以 409 重放，与本次改动无关地失败）。
    fs::remove_all(pathRoot / "manifest-pathcheck");
    sp::Config config = makeEngineConfig(pathRoot / "manifest-pathcheck");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "清单路径校验：引擎启动");
    waitEngineLeader(engine, "清单路径校验");

    const std::string strData = std::string("pathcheck-payload");
    const auto resCreate = engine.createUpload(strProject, strData.size(), sp::sha256Hex(strData),
                                               "up-pathcheck");
    check(resCreate.m_nStatus == 201, "清单路径校验：创建上传 201");
    const auto resPart = engine.putPart(strProject, resCreate.m_jsBody.value("upload_id", ""), 0,
                                        strData.data(), strData.size(), sp::sha256Hex(strData));
    check(resPart.m_nStatus == 200,
          "清单路径校验：上传分片 200（实得 " + std::to_string(resPart.m_nStatus) + " " +
              sp::canonicalJson(resPart.m_jsBody) + "）");

    const auto resComplete = engine.completeUpload(strProject,
                                                   resCreate.m_jsBody.value("upload_id", ""));
    const std::string strBlobId = resComplete.m_jsBody.value("blob_id", "");
    check(resComplete.m_nStatus == 200 && !strBlobId.empty(), "清单路径校验：完成上传得到 blob");

    const auto resPkg = engine.createPackage(strProject, "pkg-pathcheck-1");
    const std::string strPkgId = resPkg.m_jsBody.value("package_id", "");
    const auto resVer = engine.createVersion(strProject, strPkgId, "ver-pathcheck-1", 0,
                                             std::nullopt, "");
    const int nVersion = resVer.m_jsBody.value("version", 0);
    check(resPkg.m_nStatus == 201 && resVer.m_nStatus == 201 && nVersion == 1,
          "清单路径校验：包与版本就绪");

    const auto fnManifest = [&strBlobId](const std::string &strPath) {
        return sp::Json{{"metadata", {{"device", "d-pathcheck"}}},
                        {"entries", sp::Json::array({{{"path", strPath},
                                                      {"role", "raw"},
                                                      {"blob_id", strBlobId}}})}};
    };
    const auto fnCode = [](const EngineResult &res) {
        return res.m_jsBody.value("error", sp::Json::object()).value("code", std::string());
    };

    // ① 合法路径（含中文）必须原样接受并写回。
    const auto resOk = engine.setManifest(strProject, strPkgId, nVersion,
                                          fnManifest("标注/session.mcap"));
    check(resOk.m_nStatus == 200, "清单路径校验：合法中文路径 200");
    const auto resRead = engine.getVersion(strProject, strPkgId, nVersion);
    check(resRead.m_nStatus == 200 &&
              manifestPathOf(resRead.m_jsBody, 0) == "标注/session.mcap",
          "清单路径校验：合法路径原样写回（不做归一化）");

    // ② 非法单路径：400 invalid_path，且不写入（清单保持上一条）。
    const auto resBad = engine.setManifest(strProject, strPkgId, nVersion,
                                           fnManifest("raw/../escape.bin"));
    check(resBad.m_nStatus == 400 && fnCode(resBad) == "invalid_path",
          "清单路径校验：非法单路径 400 invalid_path");
    const auto resAfterBad = engine.getVersion(strProject, strPkgId, nVersion);
    check(manifestPathOf(resAfterBad.m_jsBody, 0) == "标注/session.mcap",
          "清单路径校验：被拒绝的清单不写入、不更新摘要");

    // ③ 完全重复：422 invalid_manifest（D1 沿用既有码）。
    const auto resDup = engine.setManifest(
        strProject, strPkgId, nVersion,
        sp::Json{{"metadata", sp::Json::object()},
                 {"entries", sp::Json::array({{{"path", "raw/a.bin"},
                                               {"role", "raw"},
                                               {"blob_id", strBlobId}},
                                              {{"path", "raw/a.bin"},
                                               {"role", "raw"},
                                               {"blob_id", strBlobId}}})}});
    check(resDup.m_nStatus == 422 && fnCode(resDup) == "invalid_manifest",
          "清单路径校验：完全重复 422 invalid_manifest");

    // ④ 非相邻前缀冲突 {"a","a-b","a/c"}：排序后 a 与 a/c 被 a-b 隔开，只比相邻项会漏检。
    const auto resPrefix = engine.setManifest(
        strProject, strPkgId, nVersion,
        sp::Json{{"metadata", sp::Json::object()},
                 {"entries", sp::Json::array({{{"path", "a"}, {"role", "raw"}, {"blob_id", strBlobId}},
                                              {{"path", "a-b"}, {"role", "raw"}, {"blob_id", strBlobId}},
                                              {{"path", "a/c"}, {"role", "raw"}, {"blob_id", strBlobId}}})}});
    check(resPrefix.m_nStatus == 422 && fnCode(resPrefix) == "invalid_manifest",
          "清单路径校验：非相邻前缀冲突 422 invalid_manifest");

    // ⑤ 结构错误：缺少或非数组的 entries → 400 invalid_request（D1：不由 JSON 类型异常变 500）。
    const auto resNoEntries = engine.setManifest(strProject, strPkgId, nVersion,
                                                 sp::Json{{"metadata", sp::Json::object()}});
    check(resNoEntries.m_nStatus == 400 && fnCode(resNoEntries) == "invalid_request",
          "清单路径校验：缺少 entries 400 invalid_request");
    const auto resNullEntries = engine.setManifest(
        strProject, strPkgId, nVersion,
        sp::Json{{"metadata", sp::Json::object()}, {"entries", nullptr}});
    check(resNullEntries.m_nStatus == 400 && fnCode(resNullEntries) == "invalid_request",
          "清单路径校验：entries 为 null 400 invalid_request");
    // path 字段类型错误：字符串以外一律 400 invalid_request，不做隐式转换。
    const auto resPathType = engine.setManifest(
        strProject, strPkgId, nVersion,
        sp::Json{{"metadata", sp::Json::object()},
                 {"entries", sp::Json::array({{{"path", 42}, {"role", "raw"},
                                               {"blob_id", strBlobId}}})}});
    check(resPathType.m_nStatus == 400 && fnCode(resPathType) == "invalid_request",
          "清单路径校验：path 非字符串 400 invalid_request");

    // ⑥ 校验先于 Blob 引用查询（D1 顺序）：非法路径 + 不存在的 blob 仍是 invalid_path。
    const auto resOrder = engine.setManifest(
        strProject, strPkgId, nVersion,
        sp::Json{{"metadata", sp::Json::object()},
                 {"entries", sp::Json::array({{{"path", "/etc/passwd"},
                                               {"role", "raw"},
                                               {"blob_id", "no-such-blob"}}})}});
    check(resOrder.m_nStatus == 400 && fnCode(resOrder) == "invalid_path",
          "清单路径校验：路径校验先于 Blob 引用查询");

    // ⑦ 空数组仍合法（D1：空数组沿用草稿契约，是否含 raw 由既有发布检查决定）。
    const auto resEmpty = engine.setManifest(
        strProject, strPkgId, nVersion,
        sp::Json{{"metadata", sp::Json::object()}, {"entries", sp::Json::array()}});
    check(resEmpty.m_nStatus == 200, "清单路径校验：空 entries 数组仍合法（0 条目）");

    engine.stop();
}

// B5-6.1-07 历史兼容（决策设计 D1「兼容与启用」+ §4「历史兼容」行）：新增入口校验只作用于
// **新提交**。含旧非法路径的历史版本读取、旧日志重放与快照恢复都不得被追溯拒绝。
// 现场用"绕过 HTTP 入口、直接投喂状态机命令"的方式构造——这正是升级前旧节点写下的形态。
// 判别性：把校验搬进读取/apply/restore 任一路径后，本用例的对应断言立即失败。
void testHistoricalManifestPathCompatibility(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-hist-compat";
    const std::string strPackageId = "pkg-hist-compat";
    // 旧非法路径（升级前无入口校验时写入的形态）。两个不同的非法值分别走日志重放与
    // 快照恢复，避免两条路径用同一份现场互相掩盖。
    const std::string strLogPath = "raw/../legacy-log.bin";
    const std::string strSnapshotPath = "C:\\legacy-snapshot.bin";
    // 旧日志里的草稿版本（版本 2）：验证"对既有非法清单重新 PUT 按新规则被拒绝"，
    // 与"历史读取不被追溯拒绝"同时成立。
    const std::string strDraftPath = "raw/./legacy-draft.bin";

    // 旧节点写下的版本记录形态（versionToJson 的字段集）：既有已发布版本，也有草稿。
    const auto fnVersionRecord = [&](uint64_t u64Version, const std::string &strPath,
                                     const std::string &strState) {
        return sp::dumpJson(
            {{"package_id", strPackageId},
             {"version", u64Version},
             {"state", strState},
             {"expected_parent_version", 0},
             {"latest_version", 1},
             {"note", ""},
             {"source", nullptr},
             {"created_at", "2026-01-01T00:00:00Z"},
             {"published_at", strState == "PUBLISHED" ? sp::Json("2026-01-01T00:00:00Z")
                                                      : sp::Json(nullptr)},
             {"deleted_at", nullptr},
             {"manifest_digest", sp::sha256Hex(strPath)},
             {"manifest",
              {{"metadata", {{"device", "d-legacy"}}},
               {"entries", sp::Json::array({{{"path", strPath},
                                             {"role", "raw"},
                                             {"blob_id", "legacy-blob"}}})}}}});
    };

    const auto fnVersionJson = [&](const std::string &strPath) {
        return sp::dumpJson({{"package_id", strPackageId},
                             {"version", 1},
                             {"state", "PUBLISHED"},
                             {"expected_parent_version", 0},
                             {"latest_version", 1},
                             {"note", ""},
                             {"source", nullptr},
                             {"created_at", "2026-01-01T00:00:00Z"},
                             {"published_at", "2026-01-01T00:00:00Z"},
                             {"deleted_at", nullptr},
                             {"manifest_digest", sp::sha256Hex(strPath)},
                             {"manifest", {{"metadata", {{"device", "d-legacy"}}},
                                           {"entries", sp::Json::array({{{"path", strPath},
                                                                         {"role", "raw"},
                                                                         {"blob_id", "legacy-blob"}}})}}}});
    };
    const std::string strPackageJson = sp::dumpJson({{"package_id", strPackageId},
                                                     {"project_id", strProject},
                                                     {"next_version", 2},
                                                     {"latest_version", 1},
                                                     {"created_at", "2026-01-01T00:00:00Z"}});

    fs::remove_all(pathRoot / "hist-compat");
    // 单节点集群显式配置（与 testEngineFlow 同）：留空会让 PG 副本集为空，分片写入
    // 因"未达多数派"503，与本次改动无关。
    sp::Config config = makeEngineConfig(pathRoot / "hist-compat");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "历史兼容：引擎启动");
    waitEngineLeader(engine, "历史兼容");

    // ① 旧日志重放：以旧节点的日志命令形态（put_package_meta + put_package_version）投喂
    // 状态机。升级前的节点本来就是这样写下非法清单的，没有经过任何入口校验。
    const sp::Json jsMeta = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackageId, strPackageJson)),
        "historic meta");
    check(jsMeta.value("ok", false), "历史兼容：旧日志重放写入包元数据");
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(strPackageId, 1,
                                                           fnVersionJson(strLogPath)));
    // 旧节点写下的草稿版本（版本 2）：D1 的"重新 PUT 按新规则校验"就落在它上面。
    // 直接经状态机写入，与版本 1 走同一条"升级前存量"路径。
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(
                                  strPackageId, 2,
                                  fnVersionRecord(2, strDraftPath, "DRAFT")));
    // 同一命令再投喂一次（Raft 重放的真实形态）：apply 不得因非法路径触发 fail-stop
    // 或写入失败——校验只在入口，不在状态机。旧节点日志重放正是这条路径。
    {
        const sp::Json jsReplay = sp::parseJsonStrict(
            applyCommandForTest(engine,
                                cmd::encodePutPackageVersion(
                                    strPackageId, 2,
                                    fnVersionRecord(2, strDraftPath, "DRAFT"))),
            "replay");
        check(!jsReplay.value("apply_halted", false) &&
                  !jsReplay.value("storage_failure", false),
              "历史兼容：旧日志重放不因非法路径 fail-stop（apply 不校验路径）");
    }

    // 读取历史版本：必须成功，且非法路径原样可读（读取路径不做新增校验）。
    const auto resRead = engine.getVersion(strProject, strPackageId, 1);
    check(resRead.m_nStatus == 200, "历史兼容：含旧非法路径的历史版本可读（200）");
    check(manifestPathOf(resRead.m_jsBody, 0) == strLogPath,
          "历史兼容：历史清单里的旧非法路径原样返回");
    const auto resDraft = engine.getVersion(strProject, strPackageId, 2);
    check(resDraft.m_nStatus == 200 &&
              manifestPathOf(resDraft.m_jsBody, 0) == strDraftPath,
          "历史兼容：含旧非法路径的历史草稿也可读（200）");
    const auto resReput = engine.setManifest(strProject, strPackageId, 2,
                                             resDraft.m_jsBody.value("manifest", sp::Json()));
    check(resReput.m_nStatus == 400 &&
              resReput.m_jsBody.value("error", sp::Json::object()).value("code",
                                                                        std::string()) ==
                  "invalid_path",
          "历史兼容：同一非法清单重新 PUT 按新规则 400 invalid_path（入口检查已生效；实得 " +
              std::to_string(resReput.m_nStatus) + " " +
              sp::canonicalJson(resReput.m_jsBody) + "）");

    // ② 快照恢复：把另一条旧非法路径写进 MetaState，导出 v2 快照，再恢复到一个全新的
    // MetaState（restoreSnapshotJson 的整库替换路径），逐字读回。
    const fs::path pathSnap = pathRoot / "hist-compat-snap";
    fs::remove_all(pathSnap);
    std::string strSnapshotBody;
    {
        MetaState state(makeEngineConfig(pathSnap), "node-1");
        state.open();
        check(state.putPackageVersion(strPackageId, 1, fnVersionJson(strSnapshotPath)),
              "历史兼容：快照现场写入含旧非法路径的版本记录");
        strSnapshotBody = state.snapshotJson();
        state.close();
    }
    {
        MetaState restored(makeEngineConfig(pathSnap / "restored"), "node-1");
        restored.open();
        check(restored.restoreSnapshotJson(strSnapshotBody), "历史兼容：v2 快照恢复成功");
        const auto optRestored = restored.getPackageVersion(strPackageId, 1);
        check(optRestored.has_value(), "历史兼容：恢复后历史版本记录仍存在");
        const sp::Json jsRestored =
            sp::parseJsonStrict(optRestored.value_or(std::string("{}")), "restored version");
        check(jsRestored.contains("manifest") &&
                  jsRestored["manifest"]["entries"][0]["path"] == strSnapshotPath,
              "历史兼容：快照恢复不被追溯拒绝，旧非法路径逐字保留");
        restored.close();
    }

    engine.stop();
}

// 缺陷 4：已发布标注的 Blob 暂时读不到时被当作空事件集 → 新领取者会拿空草稿提交，
// 覆盖旧标注。这里用"清单里有 annotation 条目、对象却不存在"的悬空引用复现。
void testAnnotationPublishedEventsUnreadable(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-dangling";
    const std::string strPackageId = "pkg-dangling";
    const std::string strCreatedAt = "2026-10-08T05:00:00Z";

    fs::remove_all(pathRoot / "annot-dangling");
    sp::Config config = makeEngineConfig(pathRoot / "annot-dangling");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "悬空标注条目：引擎启动");

    const std::string strPackageJson = sp::dumpJson({{"package_id", strPackageId},
                                                     {"project_id", strProject},
                                                     {"next_version", 2},
                                                     {"latest_version", 1},
                                                     {"created_at", strCreatedAt}});
    // 悬空引用：annotation 条目指向不存在的对象（真实场景是 Blob 暂时不可读）。
    const std::string strVersionJson = sp::dumpJson(
        {{"package_id", strPackageId},
         {"version", 1},
         {"state", "PUBLISHED"},
         {"created_at", strCreatedAt},
         {"published_at", strCreatedAt},
         {"manifest",
          {{"metadata", {{"device", "d"}}},
           {"entries", sp::Json::array({{{"path", "annotations/lerobot_events/v1/episode-000000.jsonl"},
                                         {"role", "annotation"},
                                         {"blob_id", "blob-missing-dangling"}}})}}}});
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackageId, strPackageJson)),
              "pkg")
              .value("ok", false),
          "包元数据写入成功");
    // 版本记录走直写分支（返回 "{}" 而非 applyResult 对象），用读回来确认落地。
    (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strPackageId, 1, strVersionJson));
    check(engine.getVersion(strProject, strPackageId, 1).m_nStatus == 200,
          "带悬空 annotation 条目的已发布版本写入成功");

    const EngineResult res = engine.annotationGetEpisode(strProject, strPackageId, 1, 0);
    check(res.m_nStatus == 503, "标注条目读不到时返回 503（可重试），而不是 200 + 空事件集");
    check(res.m_jsBody.value("error", sp::Json::object()).value("code", std::string()) ==
              "blob_unavailable",
          "错误码为 blob_unavailable");

    // Blob 可读但 JSONL 形状损坏：公开读取接口保留领域错误与可定位原因。
    waitEngineLeader(engine, "损坏标注 JSONL");
    int nBadBlob = 0;
    for (const std::string &strData : std::vector<std::string>{
             "\"abc\"\n", "[]\n", "{\"record\":[]}\n", "{\"start_us\":[]}\n"}) {
        const std::string strSha = sp::sha256Hex(strData);
        const EngineResult resCreate = engine.createUpload(
            strProject, strData.size(), strSha, "corrupt-jsonl-" + std::to_string(++nBadBlob));
        check(resCreate.m_nStatus == 201, "损坏标注：创建真实 Blob 上传");
        const std::string strUpload = resCreate.m_jsBody.value("upload_id", "");
        const EngineResult resPart = engine.putPart(
            strProject, strUpload, 0, strData.data(), strData.size(), strSha);
        check(resPart.m_nStatus == 200, "损坏标注：分片可读: " + sp::dumpJson(resPart.m_jsBody));
        const EngineResult resComplete = engine.completeUpload(strProject, strUpload);
        check(resComplete.m_nStatus == 200, "损坏标注：Blob 正常完成: " + sp::dumpJson(resComplete.m_jsBody));
        sp::Json jsVersion = sp::parseJsonStrict(strVersionJson);
        jsVersion["manifest"]["entries"][0]["blob_id"] = resComplete.m_jsBody.value("blob_id", "");
        check(metaStateForTest(engine)->putPackageVersion(strPackageId, 1, sp::dumpJson(jsVersion)),
              "损坏标注：发布条目指向真实畸形 JSONL");
        const EngineResult resBad = engine.annotationGetEpisode(strProject, strPackageId, 1, 0);
        const sp::Json jsError = resBad.m_jsBody.value("error", sp::Json::object());
        check(resBad.m_nStatus == 500 && jsError.value("code", "") == "internal_error" &&
                  jsError.value("message", std::string()).find("标注 JSONL 损坏") != std::string::npos,
              "损坏标注：返回结构化 500 和 JSONL 损坏原因，而非兜底内部错误");
    }

}

// A2-a（§11.1 惰性迁移）：源包已有 v1 标注条目时，提交必须写入 v2 条目、
// **移除**同 episode 的 v1 条目，且 Manifest 条目数不增加（旧版本仍可读）。
void testAnnotationSubmitMigratesV1Entry(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-mig";
    const std::string strPackageId = "pkg-mig";
    const std::string strBlobId = "blob-mig";
    const std::string strJsonl = "{\"record\":\"episode\",\"outcome\":null}\n";
    const std::string strBlobSha = sp::sha256Hex(strJsonl);
    const std::string strV1Path = "annotations/lerobot_events/v1/episode-000000.jsonl";
    const std::string strV2Path = "annotations/lerobot_events/v2/episode-000000.jsonl";
    const std::string strCreatedAt = "2026-10-08T05:00:00Z";
    const std::string strPublishedAt = "2026-10-08T05:00:01Z";
    const std::string strSubmissionId = "0123456789abcdef0123456789abcdef";
    const std::string strLeaseDigest = sp::sha256Hex("lease-token-mig");
    const int64_t i64NowMs = 1780000000000;

    // 已有发布版本 1（next_version=2）：其 Manifest 里带着**旧的 v1 标注条目**。
    const std::string strPackageJson = sp::dumpJson({{"package_id", strPackageId},
                                                     {"project_id", strProject},
                                                     {"next_version", 2},
                                                     {"latest_version", 1},
                                                     {"created_at", strCreatedAt}});
    sp::Json jsEntriesV1 = sp::Json::array();
    jsEntriesV1.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"},
                           {"blob_id", "b-info"}});
    jsEntriesV1.push_back({{"path", strV1Path}, {"role", "annotation"},
                           {"blob_id", "b-v1"}});
    const std::string strVersionJson = sp::dumpJson(
        {{"package_id", strPackageId},
         {"version", 1},
         {"state", "PUBLISHED"},
         {"created_at", strCreatedAt},
         {"published_at", strCreatedAt},
         {"manifest", {{"metadata", {{"device", "d"}}}, {"entries", jsEntriesV1}}}});

    ChunkRecord chunk;
    chunk.m_strChunkId = strBlobSha;
    chunk.m_u64Length = strJsonl.size();
    chunk.m_strSha256 = strBlobSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    chunk.m_i64CreatedAtMs = i64NowMs;

    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = strProject;
    object.m_u64Size = strJsonl.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strBlobSha;
    object.m_vChunks = {{0, strBlobSha, strJsonl.size()}};
    object.i64CreatedAtMs = i64NowMs;

    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 1;   // 基准发布版本
    episode.m_u64DraftRevision = 3;
    episode.m_strDraftJson = "[]";

    fs::remove_all(pathRoot / "annot-migrate");
    sp::Config config = makeEngineConfig(pathRoot / "annot-migrate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "v1→v2 迁移：引擎启动");
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    (void)applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackageId, strPackageJson));
    (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strPackageId, 1, strVersionJson));
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodeClaimAnnotationEpisode(strProject, strPackageId, 0,
                                                                    "user-mig", strLeaseDigest,
                                                                    i64NowMs + 90000, i64NowMs,
                                                                    encodeAnnotationEpisode(episode))),
              "mig claim")
              .value("ok", false),
          "v1→v2 迁移：领取 episode");
    const sp::Json jsSubmit = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeSubmitAnnotationEpisode(
                                        strProject, strPackageId, 0, strLeaseDigest, 3, 1, 1, "",
                                        strV2Path, strV1Path, "", "", strBlobId,
                                        strJsonl.size(),
                                        strBlobSha, strPublishedAt, strCreatedAt, strSubmissionId,
                                        10000, "mig-idem-1", "fp-mig-1", i64NowMs, i64NowMs)),
        "mig submit");
    check(jsSubmit.value("ok", false), "v1→v2 迁移：提交成功");
    const EngineResult resVersion = engine.getVersion(strProject, strPackageId, 2);
    check(resVersion.m_nStatus == 200, "v1→v2 迁移：读到新版本");
    const sp::Json jsManifest = resVersion.m_jsBody.value("manifest", sp::Json::object());
    std::vector<std::string> vPaths;
    for (const sp::Json &jsEntry : jsManifest.value("entries", sp::Json::array())) {
        vPaths.push_back(jsEntry.value("path", std::string()));
    }
    check(std::find(vPaths.begin(), vPaths.end(), strV2Path) != vPaths.end(),
          "迁移后写入 v2 条目");
    check(std::find(vPaths.begin(), vPaths.end(), strV1Path) == vPaths.end(),
          "迁移后移除同 episode 的 v1 条目");
    check(vPaths.size() == 2, "迁移不增加条目数（2 → 2）");
}

// A2-b（方案 §4.4/§5/§6）：带 `review` 的提交必须与新版本**同一次 apply** 原子写入；
// apply 内以**自身状态**比较 `qc_ref.annotation_digest` 与该 episode 当前已发布摘要，
// 不符返回 `qc_stale`（草稿保留、不发布新版本）。
void testAnnotationReviewAtomicAndQcStale(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-rev";
    const std::string strPackageId = "pkg-rev";
    const std::string strOldBlob = "blob-rev-old";
    const std::string strNewBlob = "blob-rev-new";
    const std::string strOldJsonl = "{\"record\":\"episode\",\"outcome\":null}\n";
    const std::string strNewJsonl = "{\"record\":\"episode\",\"outcome\":\"success\"}\n";
    const std::string strOldSha = sp::sha256Hex(strOldJsonl);
    const std::string strNewSha = sp::sha256Hex(strNewJsonl);
    // 标注路径由**配置的 v2 前缀**构造（§4.2 v1/v2 双路径）：故意用非默认命名空间，
    // 这样下面的 qc_stale 与摘要比对断言只有"引擎真的从配置取 v2 前缀"才可能成立。
    const std::string strAnnPrefixV2 = "annotations/sp-v2-wiring/";
    const std::string strAnnPath = strAnnPrefixV2 + "episode-000000.jsonl";
    const std::string strCreatedAt = "2026-10-08T06:00:00Z";
    const std::string strPublishedAt = "2026-10-08T06:00:01Z";
    const std::string strSubmissionId = "abcdef0123456789abcdef0123456789";
    const std::string strLeaseDigest = sp::sha256Hex("lease-token-rev");
    const int64_t i64NowMs = 1780001000000;

    // 已有发布版本 1：Manifest 内含该 episode 的标注条目（当前已发布内容 = strOldSha）。
    const std::string strPackageJson = sp::dumpJson({{"package_id", strPackageId},
                                                     {"project_id", strProject},
                                                     {"next_version", 2},
                                                     {"latest_version", 1},
                                                     {"created_at", strCreatedAt}});
    sp::Json jsEntries = sp::Json::array();
    jsEntries.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-info"}});
    jsEntries.push_back({{"path", strAnnPath}, {"role", "annotation"}, {"blob_id", strOldBlob}});
    const std::string strVersionJson = sp::dumpJson(
        {{"package_id", strPackageId},
         {"version", 1},
         {"state", "PUBLISHED"},
         {"created_at", strCreatedAt},
         {"published_at", strCreatedAt},
         {"manifest", {{"metadata", {{"device", "d"}}}, {"entries", jsEntries}}}});

    auto makeChunk = [&](const std::string &strSha, const std::string &strBody) {
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_strSha256 = strSha;
        chunk.m_u32PgId = 0;
        chunk.m_nDesiredReplicas = 1;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_i64CreatedAtMs = i64NowMs;
        return chunk;
    };
    auto makeObject = [&](const std::string &strBlobId, const std::string &strSha,
                          const std::string &strBody) {
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = strProject;
        object.m_u64Size = strBody.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strSha;
        object.m_vChunks = {{0, strSha, strBody.size()}};
        object.i64CreatedAtMs = i64NowMs;
        return object;
    };

    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 1;   // 基准发布版本
    episode.m_u64DraftRevision = 3;
    episode.m_strDraftJson = "[]";

    fs::remove_all(pathRoot / "annot-review");
    sp::Config config = makeEngineConfig(pathRoot / "annot-review");
    config.m_strAnnotationPathPrefixV2 = strAnnPrefixV2;
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "review 原子性：引擎启动");
    (void)applyCommandForTest(engine, cmd::encodePutChunk(makeChunk(strOldSha, strOldJsonl)));
    (void)applyCommandForTest(engine, cmd::encodePutObject(
                                         makeObject(strOldBlob, strOldSha, strOldJsonl)));
    (void)applyCommandForTest(engine, cmd::encodePutChunk(makeChunk(strNewSha, strNewJsonl)));
    (void)applyCommandForTest(engine, cmd::encodePutObject(
                                         makeObject(strNewBlob, strNewSha, strNewJsonl)));
    (void)applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackageId, strPackageJson));
    (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strPackageId, 1, strVersionJson));
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodeClaimAnnotationEpisode(strProject, strPackageId, 0,
                                                                    "user-rev", strLeaseDigest,
                                                                    i64NowMs + 90000, i64NowMs,
                                                                    encodeAnnotationEpisode(episode))),
              "rev claim")
              .value("ok", false),
          "review 原子性：领取 episode");

    auto submitWithReview = [&](const std::string &strReviewJson, const std::string &strIdemKey,
                                const std::string &strFingerprint) {
        return sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeSubmitAnnotationEpisode(
                                            strProject, strPackageId, 0, strLeaseDigest, 3, 1, 1,
                                            "", strAnnPath, "", strReviewJson, "user-rev",
                                            strNewBlob, strNewJsonl.size(), strNewSha,
                                            strPublishedAt, strCreatedAt, strSubmissionId, 10000,
                                            strIdemKey, strFingerprint, i64NowMs, i64NowMs)),
            "rev submit");
    };

    // ① qc_stale：qc_ref 指向陈旧摘要 → 拒绝，且**不发布新版本**（草稿保留）。
    const std::string strReviewStale = sp::dumpJson(
        {{"review_id", "0" + std::string(31, 'b')},
         {"reviewer_id", "user-rev"},
         {"created_at", strCreatedAt},
         {"decision", "RELABEL"},
         {"qc_ref", {{"package_id", strPackageId}, {"version", 1},
                     {"annotation_digest", std::string(64, '0')}}}});
    const sp::Json jsStale = submitWithReview(strReviewStale, "rev-idem-stale", "fp-rev-stale");
    check(!jsStale.value("ok", false) &&
              jsStale.value("code", std::string()) == "qc_stale",
          "陈旧 qc_ref 被拒为 qc_stale");
    check(engine.getVersion(strProject, strPackageId, 2).m_nStatus == 404,
          "qc_stale 时不发布新版本");

    // ② 正常提交：qc_ref 与当前已发布摘要一致 → 新版本与审核记录同一次 apply。
    const std::string strReviewOk = sp::dumpJson(
        {{"review_id", "1" + std::string(31, 'c')},
         {"reviewer_id", "user-rev"},
         {"annotator_id", ""},
         {"created_at", strPublishedAt},
         {"decision", "RELABEL"},
         {"reason", "边界修正"},
         {"qc_ref", {{"package_id", strPackageId}, {"version", 1},
                     {"annotation_digest", strOldSha}}}});
    const sp::Json jsOk = submitWithReview(strReviewOk, "rev-idem-ok", "fp-rev-ok");
    check(jsOk.value("ok", false), "带 review 的提交成功");
    const EngineResult resVersion = engine.getVersion(strProject, strPackageId, 2);
    check(resVersion.m_nStatus == 200, "同一次 apply 里发布了新版本");
    check(resVersion.m_jsBody.value("latest_version", 0ULL) == 2, "提交推进包发布头");
    const EngineResult resReviews =
        engine.annotationListReviews(strProject, strPackageId, 0, 50, "");
    check(resReviews.m_nStatus == 200 && resReviews.m_jsBody["items"].size() == 1,
          "同一次 apply 里写入了审核记录");
    const sp::Json jsReview = resReviews.m_jsBody["items"][0];
    check(jsReview.value("review_seq", 0ULL) == 1 &&
              jsReview.value("decision", std::string()) == "RELABEL",
          "审核记录序号与决策正确");
    check(jsReview.value("old_annotation_digest", std::string()) == strOldSha &&
              jsReview.value("new_annotation_digest", std::string()) == strNewSha,
          "审核记录保存修正前后摘要");
    check(jsReview.value("submission_id", std::string()) == strSubmissionId,
          "审核记录关联 submission_id");
    const EngineResult resEpisodes = engine.annotationListEpisodes(strProject, strPackageId, 50, "");
    check(resEpisodes.m_nStatus == 200 && resEpisodes.m_jsBody["items"].size() == 1 &&
              resEpisodes.m_jsBody["items"][0].value("review_seq", 0ULL) == 1 &&
              resEpisodes.m_jsBody["items"][0].value("episode_published_version", 0ULL) == 2,
          "按 episode 列状态反映发布版本与审核序号");
}

// 决策 #3-A：Raft apply 状态机不得读部署常量。currentPublishedAnnotationDigest 曾从
// m_config.m_strAnnotationPathPrefix(V2) 现场拼路，ANNOTATION_PATH_PREFIX 不同的副本重放
// 同一条日志会对 qc_stale 得出不同结论（状态分叉）。改后路径由命令携带；本用例验证
// （1）摘要与两实例的本机前缀无关（路径只来自命令），（2）basename 兜底唯一命中可用、
// 歧义或无关路径返回空串。
void testAnnotationDigestPathFromCommand(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-dg";
    const std::string strPackageId = "pkg-dg";
    const std::string strCreatedAt = "2026-10-08T07:00:00Z";
    const std::string strPublishedAt = "2026-10-08T07:00:01Z";
    const int64_t i64NowMs = 1780002000000;
    const std::string strLeaseDigest = sp::sha256Hex("lease-token-dg");

    // 已发布版本里的标注条目路径：故意落在与两个实例配置前缀都不同的命名空间。
    const std::string strExactPath = "ann-a/episode-000000.jsonl";
    const std::string strUniquePath = "ann-b/episode-000001.jsonl";
    const std::string strDupA = "dup-a/dup.jsonl";
    const std::string strDupB = "dup-b/dup.jsonl";

    struct Blob {
        std::string m_strId;
        std::string m_strBody;
        std::string m_strSha;
    };
    const std::vector<Blob> vBlobs = {
        {"dg-1", "body-1\n", sp::sha256Hex("body-1\n")},
        {"dg-2", "body-2\n", sp::sha256Hex("body-2\n")},
        {"dg-3", "body-3\n", sp::sha256Hex("body-3\n")},
        {"dg-4", "body-4\n", sp::sha256Hex("body-4\n")},
        {"dg-5", "body-5\n", sp::sha256Hex("body-5\n")},
        {"dg-6", "body-6\n", sp::sha256Hex("body-6\n")},
    };
    sp::Json jsEntries = sp::Json::array();
    jsEntries.push_back({{"path", strExactPath}, {"role", "annotation"}, {"blob_id", "dg-1"}});
    jsEntries.push_back({{"path", strUniquePath}, {"role", "annotation"}, {"blob_id", "dg-2"}});
    jsEntries.push_back({{"path", strDupA}, {"role", "annotation"}, {"blob_id", "dg-3"}});
    jsEntries.push_back({{"path", strDupB}, {"role", "annotation"}, {"blob_id", "dg-4"}});
    // 非 annotation 角色：即使 basename 与候选相同也不得参与摘要匹配。
    jsEntries.push_back(
        {{"path", "ann-c/episode-000001.jsonl"}, {"role", "raw"}, {"blob_id", "dg-5"}});
    jsEntries.push_back(
        {{"path", "ann-d/other.jsonl"}, {"role", "annotation"}, {"blob_id", "dg-6"}});

    const std::string strPackageJson =
        sp::dumpJson({{"package_id", strPackageId},
                      {"project_id", strProject},
                      {"next_version", 2},
                      {"latest_version", 1},
                      {"created_at", strCreatedAt}});
    const std::string strVersionJson = sp::dumpJson(
        {{"package_id", strPackageId},
         {"version", 1},
         {"state", "PUBLISHED"},
         {"created_at", strCreatedAt},
         {"published_at", strCreatedAt},
         {"manifest", {{"metadata", sp::Json::object()}, {"entries", jsEntries}}}});

    auto makeChunk = [&](const Blob &blob) {
        ChunkRecord chunk;
        chunk.m_strChunkId = blob.m_strSha;
        chunk.m_u64Length = blob.m_strBody.size();
        chunk.m_strSha256 = blob.m_strSha;
        chunk.m_u32PgId = 0;
        chunk.m_nDesiredReplicas = 1;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 1;
        chunk.m_i64CreatedAtMs = i64NowMs;
        return chunk;
    };
    auto makeObject = [&](const Blob &blob) {
        ObjectRecord object;
        object.m_strObjectId = blob.m_strId;
        object.m_strTenant = strProject;
        object.m_u64Size = blob.m_strBody.size();
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = blob.m_strSha;
        object.m_vChunks = {{0, blob.m_strSha, blob.m_strBody.size()}};
        object.i64CreatedAtMs = i64NowMs;
        return object;
    };

    struct Outcome {
        std::string m_strRecorded;
        std::vector<std::string> m_vDigests;
    };
    // 用不同的 ANNOTATION_PATH_PREFIX 各起一个实例，重放同一组命令与同一组显式路径。
    auto run = [&](const fs::path &pathEngine, const std::string &strPrefixV1,
                   const std::string &strPrefixV2) {
        fs::remove_all(pathEngine);
        sp::Config config = makeEngineConfig(pathEngine);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        config.m_strAnnotationPathPrefix = strPrefixV1;
        config.m_strAnnotationPathPrefixV2 = strPrefixV2;
        DistributedEngine engine(config);
        check(engine.start(), "摘要路径：引擎启动");
        for (const Blob &blob : vBlobs) {
            (void)applyCommandForTest(engine, cmd::encodePutChunk(makeChunk(blob)));
            (void)applyCommandForTest(engine, cmd::encodePutObject(makeObject(blob)));
        }
        (void)applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackageId, strPackageJson));
        (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strPackageId, 1,
                                                                       strVersionJson));

        // 走 apply 审核路径：命令携带显式路径（Leader 侧才依配置算路径），验证 apply
        // 只用命令里的路径即可算出基准摘要。
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = strProject;
        episode.m_strPackageId = strPackageId;
        episode.m_u64EpisodeIndex = 0;
        episode.m_u64PublishedVersion = 1;
        episode.m_u64DraftRevision = 1;
        (void)applyCommandForTest(engine, cmd::encodeClaimAnnotationEpisode(
                                               strProject, strPackageId, 0, "user-dg",
                                               strLeaseDigest, i64NowMs + 90000, i64NowMs,
                                               encodeAnnotationEpisode(episode)));
        const std::string strReviewJson =
            sp::dumpJson({{"review_id", std::string(32, 'd')}, {"created_at", strPublishedAt}});
        const sp::Json jsReview = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodePutAnnotationReview(
                                            strProject, strPackageId, 0, strLeaseDigest,
                                            strExactPath, "", strReviewJson, "", "", i64NowMs,
                                            i64NowMs)),
            "digest review");
        check(jsReview.value("ok", false), "摘要路径：审核记录提交成功");
        const EngineResult resReviews =
            engine.annotationListReviews(strProject, strPackageId, 0, 50, "");
        std::string strRecorded;
        if (resReviews.m_nStatus == 200 && resReviews.m_jsBody["items"].size() == 1U) {
            strRecorded =
                resReviews.m_jsBody["items"][0].value("old_annotation_digest", std::string());
        }
        Outcome outcome;
        outcome.m_strRecorded = strRecorded;
        outcome.m_vDigests.push_back(
            annotationDigestForTest(engine, strProject, strPackageId, 0, strExactPath, ""));
        outcome.m_vDigests.push_back(annotationDigestForTest(
            engine, strProject, strPackageId, 0, "moved/episode-000001.jsonl", ""));
        outcome.m_vDigests.push_back(
            annotationDigestForTest(engine, strProject, strPackageId, 0, "moved/dup.jsonl", ""));
        outcome.m_vDigests.push_back(
            annotationDigestForTest(engine, strProject, strPackageId, 0, "moved/none.jsonl", ""));
        outcome.m_vDigests.push_back(
            annotationDigestForTest(engine, strProject, strPackageId, 0, "", strExactPath));
        outcome.m_vDigests.push_back(
            annotationDigestForTest(engine, strProject, strPackageId, 0, strExactPath,
                                    strExactPath));
        return outcome;
    };
    const Outcome outA = run(pathRoot / "digest-a", "instance-a/v1/", "instance-a/v2/");
    const Outcome outB = run(pathRoot / "digest-b", "instance-b/v1/", "instance-b/v2/");

    const std::string strShaExact = vBlobs[0].m_strSha;
    const std::string strShaUnique = vBlobs[1].m_strSha;
    // ① apply 审核路径的基准摘要 = 命令路径命中的 Blob 摘要（配置前缀在这里毫不相干）。
    check(outA.m_strRecorded == strShaExact,
          "摘要路径：审核记录基准摘要取自命令携带的路径");
    check(outB.m_strRecorded == strShaExact,
          "摘要路径：不同配置前缀的实例对同一命令得到相同基准摘要");
    // ② 全部判定在两实例上逐项一致（摘要函数不读 m_config）。
    check(outA.m_vDigests == outB.m_vDigests, "摘要路径：结果与实例的标注前缀配置无关");
    check(outA.m_vDigests[0] == strShaExact, "摘要路径：精确路径命中");
    check(outA.m_vDigests[1] == strShaUnique,
          "摘要路径：basename 唯一同名兜底命中（忽略非 annotation 角色）");
    check(outA.m_vDigests[2].empty(), "摘要路径：basename 歧义（多个同名标注条目）返回空串");
    check(outA.m_vDigests[3].empty(), "摘要路径：无关路径返回空串");
    check(outA.m_vDigests[4] == strShaExact, "摘要路径：legacy 路径精确命中");
    check(outA.m_vDigests[5] == strShaExact, "摘要路径：v2/v1 同路径去重后仍命中");
}

// 3.3 review 提交只推进 review_seq；claim 必须以当前记录为底、不得把 review_seq 写回旧值。
// 判别性：恢复"快照新鲜"判断（旧实现）后，第二条 review_seq 断言失败（回退到 1 并覆盖）。
void testAnnotationClaimKeepsReviewSeq(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-claim-review";
    const std::string strPackageId = "pkg-claim-review";
    const std::string strUserId = "user-claim-review";
    const std::string strDigest = sp::sha256Hex("lease-token-claim-review");
    const int64_t i64NowMs = 1780021000000;
    fs::remove_all(pathRoot / "claim-review");
    DistributedEngine engine(makeEngineConfig(pathRoot / "claim-review"));
    check(engine.start(), "claim review_seq：引擎启动");

    // 首次领取，建立记录（draft_revision=0、published_version=0、review_seq=0）。
    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_strDraftJson = "[]";
    const std::string strClaimJson = encodeAnnotationEpisode(episode);
    const sp::Json jsClaim = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimAnnotationEpisode(
                                        strProject, strPackageId, 0, strUserId, strDigest,
                                        i64NowMs + 900000, i64NowMs, strClaimJson)),
        "claim");
    check(jsClaim.value("ok", false), "claim review_seq：首次领取成功");

    // 构造审核记录：apply 内分配 review_seq=1 并写回 episode 记录。
    const sp::Json jsReviewBody = {{"review_id", "rev-1"},
                                   {"decision", "ACCEPT"},
                                   {"created_at", "2026-01-01T00:00:00Z"}};
    const sp::Json jsReview = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodePutAnnotationReview(strProject, strPackageId, 0, strDigest,
                                                           "", "", sp::dumpJson(jsReviewBody),
                                                           "", "", 0, i64NowMs + 1)),
        "review");
    check(jsReview.value("ok", false), "claim review_seq：审核记录已写入");
    check(jsReview.value("response", sp::Json::object()).value("review_seq", 0ULL) == 1,
          "claim review_seq：首次审核分配序号 1");

    // 关键：用**最初的**领取决照（含 review_seq=0）再次领取。draft_revision/published_version
    // 都没变，旧实现会把它判为"快照新鲜"整份采纳，review_seq 被写回 0；修复后以当前记录
    // 为底，review_seq 保持 1。
    const sp::Json jsReclaim = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimAnnotationEpisode(
                                        strProject, strPackageId, 0, strUserId, strDigest,
                                        i64NowMs + 1800000, i64NowMs + 2, strClaimJson)),
        "reclaim");
    check(jsReclaim.value("ok", false), "claim review_seq：用旧快照再次领取成功");
    const auto optAfterClaim = decodeAnnotationEpisode(
        jsReclaim.value("response", sp::Json::object()).value("episode_json", "{}"));
    check(optAfterClaim.has_value() && optAfterClaim->m_u64ReviewSeq == 1,
          "claim review_seq：领取不回退 review_seq（旧实现会写回 0）");

    // 第二条审核必须拿到序号 2（若 review_seq 被回退，会重复分配 1 覆盖已有审核记录）。
    const sp::Json jsReview2Body = {{"review_id", "rev-2"},
                                    {"decision", "ESCALATE"},
                                    {"created_at", "2026-01-01T00:00:01Z"}};
    const sp::Json jsReview2 = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodePutAnnotationReview(strProject, strPackageId, 0, strDigest,
                                                           "", "", sp::dumpJson(jsReview2Body),
                                                           "", "", 0, i64NowMs + 3)),
        "review2");
    check(jsReview2.value("ok", false), "claim review_seq：第二条审核写入成功");
    check(jsReview2.value("response", sp::Json::object()).value("review_seq", 0ULL) == 2,
          "claim review_seq：第二条审核分配序号 2（审计不丢）");
    engine.stop();
}

// B5-6.4-01（决策设计 D2）：标注提交必须在**序列化之前**把请求 draft_revision 绑定到
// 读到的草稿快照。可出错的交错：Leader 先读到 rev4，保存 rev5 的命令随后生效，submit
// 再以请求携带的 rev5 进入 apply——此时 apply 里"当前修订号 == 请求修订号"两边都是 5，
// 单靠 apply 的检查无法发现 JSONL 正文取自 rev4。
// 判据（D2 + 决策设计 §4「提交」行）：不发布由 rev4 生成的 JSONL；预检拒绝不写 Blob；
// 预检之后发生的并发保存由 apply 拒绝且不产生可见版本。
// 判别性：撤销 annotationSubmit 的修订号预检后，第一段提交返回 201 并发布一个内容来自
// rev4 的新版本（"不发布错误 JSONL"与"预检拒绝不写 Blob"两处断言同时失败）。
void testAnnotationSubmitDraftRevisionBinding(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-d2";
    const std::string strPackageId = "pkg-d2";
    const std::string strUserId = "user-d2";
    const std::string strLeaseToken = "lease-token-d2";
    const std::string strLeaseDigest = sp::sha256Hex(strLeaseToken);
    // 租约期限由**本机真实时钟**推出：apply 用命令携带的 now_ms 判过期，而提交命令的
    // now_ms 由 annotationSubmit 取真实时钟；固定常量会让租约在测试机上早已过期。
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const int64_t i64ExpiresMs = i64NowMs + 3600000;

    fs::remove_all(pathRoot / "annot-d2");
    sp::Config config = makeEngineConfig(pathRoot / "annot-d2");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "D2 修订绑定：引擎启动");
    waitEngineLeader(engine, "D2 修订绑定");

    // 版本 1 已发布；工作区 READY 且冻结的原始映射指纹与它一致（否则 apply 会以
    // invalid_state 拒绝，测不到修订号判据）。
    sp::Json jsEntries = sp::Json::array();
    jsEntries.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-raw-d2"}});
    const std::string strRawDigest = sp::rawMappingDigest(jsEntries);
    const std::string strPackageJson =
        sp::dumpJson({{"package_id", strPackageId},
                      {"project_id", strProject},
                      {"next_version", 2},
                      {"latest_version", 1},
                      {"created_at", "2026-10-14T00:00:00Z"}});
    const std::string strVersionJson = sp::dumpJson(
        {{"package_id", strPackageId},
         {"version", 1},
         {"state", "PUBLISHED"},
         {"created_at", "2026-10-14T00:00:00Z"},
         {"published_at", "2026-10-14T00:00:00Z"},
         {"manifest", {{"metadata", sp::Json::object()}, {"entries", jsEntries}}}});
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackageId, strPackageJson)),
              "d2 pkg")
              .value("ok", false),
          "D2 修订绑定：包记录写入");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageVersion(strPackageId, 1, strVersionJson)),
              "d2 ver")
              .value("ok", true),
          "D2 修订绑定：版本 1 发布头写入");

    AnnotationWorkspaceRecord workspace;
    workspace.m_strProjectId = strProject;
    workspace.m_strPackageId = strPackageId;
    workspace.m_u64SourceVersion = 1;
    workspace.m_strRawDigest = strRawDigest;
    workspace.m_strPrepState = "READY";
    workspace.i64UpdatedAtMs = i64NowMs;
    check(metaStateForTest(engine)->putGeneric(MetaState::cfMeta(),
                                               keyAnnotationWorkspace(strProject, strPackageId),
                                               encodeAnnotationWorkspace(workspace)),
          "D2 修订绑定：工作区 READY（指纹与版本 1 一致）");

    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 1;
    episode.m_u64DraftRevision = 4;
    episode.m_strDraftJson = "[]";
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodeClaimAnnotationEpisode(
                                               strProject, strPackageId, 0, strUserId,
                                               strLeaseDigest, i64ExpiresMs, i64NowMs,
                                               encodeAnnotationEpisode(episode))),
              "d2 claim")
              .value("ok", false),
          "D2 修订绑定：领取 episode（rev4）");

    // 第一段：请求声称提交 rev5，而 Leader 读到的是 rev4；保存 rev5 的命令在
    // "快照已读、提交尚未发生"的窗口里生效。用既有的块写入缝精确落在这个窗口内。
    int nBlobWriteHookCalls = 0;
    setChunkWriteBeforeCommitHookForTest(
        engine,
        [&engine, &nBlobWriteHookCalls, &strProject, &strPackageId, &strLeaseDigest, i64NowMs]() {
            ++nBlobWriteHookCalls;
            (void)applyCommandForTest(
                engine,
                cmd::encodePutAnnotationDraft(strProject, strPackageId, 0, strLeaseDigest, 4,
                                              sp::dumpJson(sp::Json::array({"rev5"})), "",
                                              i64NowMs + 1000));
        });
    const EngineResult resStale = engine.annotationSubmit(strProject, strPackageId, 0, strLeaseToken,
                                                          5, 1, "d2-idem-stale",
                                                          sp::Json::object(), strUserId);
    check(resStale.m_nStatus == 409 &&
              resStale.m_jsBody["error"].value("code", std::string()) == "draft_conflict",
          "D2 修订绑定：请求 rev5 却读到 rev4 -> 409 draft_conflict（实际 " +
              std::to_string(resStale.m_nStatus) + " " + sp::dumpJson(resStale.m_jsBody) + "）");
    check(nBlobWriteHookCalls == 0,
          "D2 修订绑定：预检拒绝不写 Blob（块写入一次都没发生，实际 " +
              std::to_string(nBlobWriteHookCalls) + " 次）");
    check(engine.getVersion(strProject, strPackageId, 2).m_nStatus == 404,
          "D2 修订绑定：不发布由 rev4 生成的 JSONL（没有版本 2）");
    const auto optPkgAfterStale = packageMetaRawForTest(engine, strPackageId);
    check(optPkgAfterStale.has_value() &&
              sp::parseJsonStrict(*optPkgAfterStale, "d2 pkg").value("latest_version", 0ULL) == 1ULL,
          "D2 修订绑定：发布头仍停在版本 1");

    // 第二段：预检通过（请求 rev4 = 快照 rev4）之后才推进修订号 —— apply 的第二道检查
    // 必须拒绝，且不产生可见版本（已写下的 Blob 未被引用，交给既有孤儿回收）。
    setChunkWriteBeforeCommitHookForTest(
        engine, [&engine, &strProject, &strPackageId, &strLeaseDigest, i64NowMs]() {
            (void)applyCommandForTest(
                engine,
                cmd::encodePutAnnotationDraft(strProject, strPackageId, 0, strLeaseDigest, 4,
                                              sp::dumpJson(sp::Json::array({"rev5"})), "",
                                              i64NowMs + 2000));
        });
    const EngineResult resRace = engine.annotationSubmit(strProject, strPackageId, 0, strLeaseToken, 4,
                                                         1, "d2-idem-race", sp::Json::object(),
                                                         strUserId);
    check(resRace.m_nStatus == 409 &&
              resRace.m_jsBody["error"].value("code", std::string()) == "draft_conflict",
          "D2 修订绑定：预检之后保存推进 -> apply 拒绝且不产生可见版本（实际 " +
              std::to_string(resRace.m_nStatus) + " " + sp::dumpJson(resRace.m_jsBody) + "）");
    check(engine.getVersion(strProject, strPackageId, 2).m_nStatus == 404,
          "D2 修订绑定：apply 拒绝后仍没有版本 2");
    engine.stop();
}

// B5-6.4-02：原清单称领取会额外写一条"无用的幂等记录"。核对基线后该写入不存在
// （applyClaimAnnotationEpisode 只写 episode 键），因此本条只补核验：不重复删除、
// 也不引入新的幂等缓存。判据（决策设计 §4「幂等与 Web」行 + 整批设计 §1 勘误）：
//   领取只写 episode；同一用户重新领取仍轮换租约令牌；他人有效期内的租约不被夺取。
// 判别性：若把 claim 的 apply 改成额外写幂等记录（或去掉令牌轮换），本用例的键计数/
// 令牌断言立即失败。
void testAnnotationClaimWritesOnlyEpisodeAndRotatesLease(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-claim02";
    const std::string strPackageId = "pkg-claim02";
    const std::string strUserA = "user-claim02-a";
    const std::string strUserB = "user-claim02-b";
    const std::string strDigestA1 = sp::sha256Hex("lease-a1");
    const std::string strDigestA2 = sp::sha256Hex("lease-a2");
    const std::string strDigestB = sp::sha256Hex("lease-b");
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const int64_t i64ExpiresMs = i64NowMs + 3600000;

    fs::remove_all(pathRoot / "annot-claim02");
    sp::Config config = makeEngineConfig(pathRoot / "annot-claim02");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "B5-6.4-02：引擎启动");
    waitEngineLeader(engine, "B5-6.4-02");
    MetaState *pMeta = metaStateForTest(engine);

    const auto fnEpisodeKeys = [&]() {
        return pMeta->scanGeneric(MetaState::cfMeta(),
                                  keyAnnotationEpisodePackagePrefix(strProject, strPackageId))
            .size();
    };
    const auto fnIdempotencyKeys = [&]() {
        return pMeta->scanGeneric(MetaState::cfIdempotency(),
                                  keyIdempotencyPrefix(strProject))
            .size();
    };
    check(fnEpisodeKeys() == 0 && fnIdempotencyKeys() == 0, "B5-6.4-02：领取前 episode 与幂等键族都是空的");

    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64DraftRevision = 0;
    episode.m_strDraftJson = "[]";
    const auto fnClaim = [&](const std::string &strUser, const std::string &strDigest) {
        return sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeClaimAnnotationEpisode(
                                            strProject, strPackageId, 0, strUser, strDigest,
                                            i64ExpiresMs, i64NowMs, encodeAnnotationEpisode(episode))),
            "claim02");
    };
    check(fnClaim(strUserA, strDigestA1).value("ok", false), "B5-6.4-02：用户 A 首次领取成功");
    check(fnEpisodeKeys() == 1,
          "B5-6.4-02：领取只写 episode 一条记录（实际 " + std::to_string(fnEpisodeKeys()) + " 条）");
    check(fnIdempotencyKeys() == 0,
          "B5-6.4-02：领取不写任何幂等记录（实际 " + std::to_string(fnIdempotencyKeys()) + " 条）");

    // 同一用户重新领取：状态机内的租约令牌摘要必须换成新的（旧标签页因此只读），
    // 且草稿/发布版本不被回退。
    check(fnClaim(strUserA, strDigestA2).value("ok", false), "B5-6.4-02：同一用户重新领取成功");
    const auto optAfterReclaim = decodeAnnotationEpisode(
        annotationEpisodeRawForTest(engine, strProject, strPackageId, 0).value_or("{}"));
    check(optAfterReclaim.has_value() && optAfterReclaim->m_strLeaseTokenDigest == strDigestA2,
          "B5-6.4-02：同一用户重新领取轮换租约令牌");
    check(optAfterReclaim.has_value() && optAfterReclaim->m_strDraftJson == "[]",
          "B5-6.4-02：重新领取不改写草稿内容");
    check(fnIdempotencyKeys() == 0, "B5-6.4-02：重新领取同样不写幂等记录");
    check(fnEpisodeKeys() == 1, "B5-6.4-02：重新领取不新增 episode 记录");

    // 其他用户在有效租约期内领取：拒绝，且不得改动当前持有者的令牌。
    const sp::Json jsB = fnClaim(strUserB, strDigestB);
    check(!jsB.value("ok", true) && jsB.value("code", std::string()) == "lease_conflict",
          "B5-6.4-02：他人在有效租约期内领取被拒（lease_conflict）");
    const auto optAfterB = decodeAnnotationEpisode(
        annotationEpisodeRawForTest(engine, strProject, strPackageId, 0).value_or("{}"));
    check(optAfterB.has_value() && optAfterB->m_strLeaseTokenDigest == strDigestA2 &&
              optAfterB->m_strLeaseUserId == strUserA,
          "B5-6.4-02：被拒的领取不改动持有者的令牌与身份");
    engine.stop();
}

// B5-6.4-03（决策设计 D3）：annotationRelease 必须解析 apply 结果，不能"有结果就 204"。
// 判据（决策设计 §4「释放」行 + D3 表）：
//   结构合法 ok=true（含记录已不存在）            -> 204
//   结构合法 ok=false + code=lease_conflict       -> 204，无操作（不得释放他人租约）
//   提交未完成/存储失败/结果不可解析/缺字段/未知码 -> 503 database_unavailable
// 第二段用 MetaState 的"下一条批落盘失败"测试缝把 503 分支做成确定性证据：若注入被
// 维护线程的批提前消耗（此时释放正常成功）就重新领取后重试，直到本次释放确实落在失败
// 的批上——不靠 sleep 猜时序。释放命令直接投喂状态机（applyCommandForTest），不再走
// Raft 提交：失败条目在 Raft 中仍属已提交，apply 工作线程会按"失败停在原条目、后续心跳
// 重试"的既定语义再次施加，503 之后租约可能被重试合法清空，调用返回后检查"租约未变"
// 必然与重试竞态。真实 applyBatch 失败与租约不变仍由同一条 release 命令确定性验证；
// annotationRelease 对 storage_failure 的 503 映射另用既有结果串测试缝覆盖。
// 判别性：撤销 annotationRelease 的结果解析（恢复"有结果就 204"）后，503 与
// "坏结果不得当成功"两处断言同时失败。
void testAnnotationReleaseParsesApplyResult(const fs::path &pathRoot) {
    using namespace sp::engine;
    // ---- 纯解析：结果串 -> 204/503 的分类（与提交路径共用同一份判据）----
    check(parseReleaseAnnotationResultForTest(R"({"ok":true,"code":"ok","response":{}})") == 0,
          "release 结果：结构合法 ok=true -> 204");
    check(parseReleaseAnnotationResultForTest(
              R"({"ok":false,"code":"lease_conflict","message":"租约令牌不匹配"})") == 1,
          "release 结果：lease_conflict -> 幂等 204（不释放他人租约、不改成 403）");
    check(parseReleaseAnnotationResultForTest(R"({})") == 2,
          "release 结果：空对象缺 ok 字段 -> 503（不得当成功）");
    check(parseReleaseAnnotationResultForTest(R"({"code":"lease_conflict"})") == 2,
          "release 结果：缺 ok 字段 -> 503");
    check(parseReleaseAnnotationResultForTest(R"({"ok":"true"})") == 2,
          "release 结果：ok 非布尔 -> 503");
    check(parseReleaseAnnotationResultForTest("not-json") == 2,
          "release 结果：坏 JSON -> 503");
    check(parseReleaseAnnotationResultForTest(
              R"({"ok":false,"code":"storage_failure","storage_failure":true})") == 2,
          "release 结果：落盘失败 -> 503");
    check(parseReleaseAnnotationResultForTest(
              R"({"ok":false,"code":"database_unavailable","storage_failure":true})") == 2,
          "release 结果：存储失败码 -> 503");
    check(parseReleaseAnnotationResultForTest(R"({"ok":false,"code":"future_unknown_code"})") == 2,
          "release 结果：未知失败码 -> 503（不得当成无操作成功）");
    check(parseReleaseAnnotationResultForTest(R"({"ok":false})") == 2,
          "release 结果：失败但缺 code -> 503");

    // ---- 端到端：真实 Raft 提交 + apply（落盘失败段直接投喂状态机，避免已提交
    // 失败条目的心跳重试与"租约未变"检查竞态） ----
    const std::string strProject = "proj-rel03";
    const std::string strPackageId = "pkg-rel03";
    const std::string strUserA = "user-rel03-a";
    const std::string strTokenA = "lease-token-rel03-a";
    const std::string strTokenOther = "lease-token-rel03-other";
    const std::string strDigestA = sp::sha256Hex(strTokenA);
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const int64_t i64ExpiresMs = i64NowMs + 3600000;

    fs::remove_all(pathRoot / "annot-rel03");
    sp::Config config = makeEngineConfig(pathRoot / "annot-rel03");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "B5-6.4-03：引擎启动");
    waitEngineLeader(engine, "B5-6.4-03");

    // ---- 结果形状 -> HTTP 的**接线**断言 ----
    // 用测试缝直接替换释放路径取到的结果串：真实故障注入只能覆盖"提交未完成"（走
    // propose 返回空），覆盖不到"结果不可解析/未知失败码"这类跨版本边界的形状。
    // 判别性：撤销 annotationRelease 的结果解析（回到"有结果就报成功"）后，这几条
    // 503 断言立即变成 204，用例失败。
    setReleaseApplyResultForTest(engine, R"({"ok":false,"code":"future_unknown_code"})");
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenA).m_nStatus == 503,
          "B5-6.4-03 接线：未知失败码 -> 503（不得报成功）");
    setReleaseApplyResultForTest(engine, R"({})");
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenA).m_nStatus == 503,
          "B5-6.4-03 接线：缺 ok 字段 -> 503");
    setReleaseApplyResultForTest(engine, "not-json");
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenA).m_nStatus == 503,
          "B5-6.4-03 接线：坏 JSON -> 503");
    setReleaseApplyResultForTest(engine, R"({"ok":false,"code":"lease_conflict"})");
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenA).m_nStatus == 204,
          "B5-6.4-03 接线：令牌不匹配（lease_conflict）-> 幂等 204");
    setReleaseApplyResultForTest(engine, R"({"ok":true,"code":"ok","response":{}})");
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenA).m_nStatus == 204,
          "B5-6.4-03 接线：结构合法 ok=true -> 204");
    clearReleaseApplyResultForTest(engine);

    // 记录都不存在时释放：幂等 204（apply 返回 ok=true）。
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenA).m_nStatus == 204,
          "B5-6.4-03：未领取过的 episode 释放 -> 204（幂等）");

    const auto fnClaim = [&]() {
        AnnotationEpisodeRecord episode;
        episode.m_strProjectId = strProject;
        episode.m_strPackageId = strPackageId;
        episode.m_u64EpisodeIndex = 0;
        episode.m_strDraftJson = "[]";
        return sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeClaimAnnotationEpisode(
                                            strProject, strPackageId, 0, strUserA, strDigestA,
                                            i64ExpiresMs, i64NowMs, encodeAnnotationEpisode(episode))),
            "rel03 claim");
    };
    const auto fnLeaseIntact = [&]() {
        const auto optEpisode = decodeAnnotationEpisode(
            annotationEpisodeRawForTest(engine, strProject, strPackageId, 0).value_or("{}"));
        return optEpisode.has_value() && optEpisode->m_strLeaseTokenDigest == strDigestA &&
               optEpisode->m_strLeaseUserId == strUserA;
    };

    check(fnClaim().value("ok", false), "B5-6.4-03：用户 A 领取 episode");
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenOther).m_nStatus == 204,
          "B5-6.4-03：令牌不匹配释放 -> 204（契约如此）");
    check(fnLeaseIntact(), "B5-6.4-03：令牌不匹配的释放没有释放他人租约");
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenA).m_nStatus == 204,
          "B5-6.4-03：正确令牌释放 -> 204");
    const auto optReleased = decodeAnnotationEpisode(
        annotationEpisodeRawForTest(engine, strProject, strPackageId, 0).value_or("{}"));
    check(optReleased.has_value() && optReleased->m_strLeaseTokenDigest.empty() &&
              optReleased->m_strLeaseUserId.empty(),
          "B5-6.4-03：正确令牌的释放确实清空了租约");
    check(engine.annotationRelease(strProject, strPackageId, 0, strTokenA).m_nStatus == 204,
          "B5-6.4-03：重复释放 -> 204（幂等）");

    // 落盘失败：直接投喂 release apply，避免 Raft 对已提交失败条目的自动重试把租约
    // 合法清空后再检查"未改动"。真实 applyBatch 失败、失败形状与租约不变在同一次
    // 同步调用内断言；注入被维护线程批提前消耗时重新领取重试。
    bool bStorageFailureSeen = false;
    for (int nAttempt = 0; nAttempt < 16 && !bStorageFailureSeen; ++nAttempt) {
        check(fnClaim().value("ok", false), "B5-6.4-03：重新领取以准备落盘失败场景");
        metaStateForTest(engine)->failNextBatchForTest();
        const sp::Json jsApplyFail = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeReleaseAnnotationLease(
                                            strProject, strPackageId, 0, strDigestA)),
            "rel03 release apply failure");
        if (jsApplyFail.value("storage_failure", false)) {
            bStorageFailureSeen = true;
            check(!jsApplyFail.value("ok", true),
                  "B5-6.4-03：落盘失败不得报告成功");
            check(jsApplyFail.value("code", std::string()) == "database_unavailable",
                  "B5-6.4-03：落盘失败 -> database_unavailable");
            check(fnLeaseIntact(), "B5-6.4-03：落盘失败的释放没有改动租约记录");
            break;
        }
        // 注入被别的批消耗：本次释放正常成功，重新领取后重试。
        check(jsApplyFail.value("ok", false),
              "B5-6.4-03：注入未落在本次释放上时按正常成功处理");
    }
    check(bStorageFailureSeen, "B5-6.4-03：落盘失败必须返回 storage_failure");

    // 释放入口对 storage_failure 结果串必须映射为 503（不得把未生效的释放报成成功）。
    setReleaseApplyResultForTest(
        engine, R"({"ok":false,"code":"database_unavailable","message":"释放落盘失败","response":{},"storage_failure":true})");
    const EngineResult resStorageFailure =
        engine.annotationRelease(strProject, strPackageId, 0, strTokenA);
    check(resStorageFailure.m_nStatus == 503,
          "B5-6.4-03：落盘失败必须报 503（不得把未生效的释放报成成功）");
    check(resStorageFailure.m_jsBody["error"].value("code", std::string()) ==
              "database_unavailable",
          "B5-6.4-03：落盘失败 -> 503 database_unavailable");
    clearReleaseApplyResultForTest(engine);
    engine.stop();
}

// B5-6.4-04（整批设计 §5.1 后半）：已有标注工作区的源包 raw 冻结。
// 判据：通用发布在 apply 内读工作区，候选 raw 摘要不同 -> 409 invalid_state（相同 raw
// 仍可改 annotation/auxiliary 与元数据）；没有工作区的普通包保持原发布规则；坏工作区
// 记录 fail-closed 503；建立工作区前核验"首期来源 raw 摘要 == 当前发布头 raw 摘要"，
// 陈旧准备返回 409 invalid_state 且不建立坏工作区；已存在工作区不改固定来源；
// 幂等重放先于核验；历史 op 的语义保留（不追溯拒绝旧日志）。
// 判别性：撤销 publish 的冻结检查或 prepare 的来源核验后，本用例的 409/503 断言立即失败。
void testAnnotationWorkspaceRawFreeze(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-b54frz";
    const std::string strPkgFrz = "pkg-b54frz-frz";
    const std::string strPkgPlain = "pkg-b54frz-plain";
    const std::string strPkgPrep = "pkg-b54frz-prep";
    const std::string strPkgReplay = "pkg-b54frz-replay";
    const std::string strPkgLegacy = "pkg-b54frz-legacy";
    fs::remove_all(pathRoot / "b54-freeze");
    sp::Config config = makeEngineConfig(pathRoot / "b54-freeze");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "B5-6.4-04 冻结：引擎启动");
    waitEngineLeader(engine, "B5-6.4-04 冻结");
    MetaState *pMeta = metaStateForTest(engine);

    // 三份清单：R1 = 原始映射 H1（raw b-old）；R2 = 换了 raw（raw b-new）；
    // R3 = raw 仍是 R1，只多一个 annotation 条目（"相同 raw 可改其它条目"）。
    sp::Json jsRaw1 = sp::Json::array();
    jsRaw1.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-old"}});
    sp::Json jsRaw2 = sp::Json::array();
    jsRaw2.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-new"}});
    sp::Json jsRaw3 = sp::Json::array();
    jsRaw3.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-old"}});
    jsRaw3.push_back({{"path", "annotations/episode-000000.jsonl"}, {"role", "annotation"},
                      {"blob_id", "b-ann"}});
    const std::string strH1 = sp::rawMappingDigest(jsRaw1);
    const std::string strH2 = sp::rawMappingDigest(jsRaw2);
    check(!strH1.empty() && strH1 != strH2, "B5-6.4-04 冻结：两份原始映射指纹不同");
    const auto fnManifest = [](const sp::Json &jsEntries) {
        return sp::Json{{"metadata", sp::Json::object()}, {"entries", jsEntries}};
    };
    const auto fnVersionJson = [&](const std::string &strPackageId, uint64_t u64Version,
                                   uint64_t u64Parent, const std::string &strState,
                                   const sp::Json &jsEntries, const std::string &strDigest) {
        return sp::dumpJson({{"package_id", strPackageId},
                             {"version", u64Version},
                             {"expected_parent_version", u64Parent},
                             {"state", strState},
                             {"created_at", "2026-10-16T00:00:00Z"},
                             {"published_at", u64Parent == 0 && strState == "PUBLISHED"
                                                  ? sp::Json("2026-10-16T00:00:00Z")
                                                  : sp::Json(nullptr)},
                             {"manifest_digest", strDigest},
                             {"manifest", fnManifest(jsEntries)}});
    };
    const auto fnPackageJson = [&](const std::string &strPackageId, const std::string &strProjectId,
                                   uint64_t u64Next, uint64_t u64Latest) {
        return sp::dumpJson({{"package_id", strPackageId},
                             {"project_id", strProjectId},
                             {"next_version", u64Next},
                             {"latest_version", u64Latest},
                             {"created_at", "2026-10-16T00:00:00Z"}});
    };
    const auto fnWriteWorkspace = [&](const std::string &strPackageId, const std::string &strRaw) {
        AnnotationWorkspaceRecord workspace;
        workspace.m_strProjectId = strProject;
        workspace.m_strPackageId = strPackageId;
        workspace.m_u64SourceVersion = 1;
        workspace.m_strRawDigest = strRaw;
        workspace.m_strPrepState = "READY";
        workspace.m_strTaskId = "task-frz";
        return pMeta->putGeneric(MetaState::cfMeta(),
                                 keyAnnotationWorkspace(strProject, strPackageId),
                                 encodeAnnotationWorkspace(workspace));
    };

    // ---- ① 发布侧：工作区先建立，改变 raw 的新发布被拒 ----
    check(fnWriteWorkspace(strPkgFrz, strH1), "B5-6.4-04 冻结：工作区 READY（冻结 H1）");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodePutPackageMeta(
                                      strPkgFrz, fnPackageJson(strPkgFrz, strProject, 4, 1))),
              "frz pkg")
              .value("ok", false),
          "B5-6.4-04 冻结：冻结包记录写入（发布头 = 1）");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodePutPackageVersion(
                                      strPkgFrz, 1,
                                      fnVersionJson(strPkgFrz, 1, 0, "PUBLISHED", jsRaw1, "m1"))),
              "frz v1")
              .value("ok", true),
          "B5-6.4-04 冻结：写入已发布版本 1（raw R1）");
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(strPkgFrz, 2,
                                             fnVersionJson(strPkgFrz, 2, 1, "DRAFT", jsRaw2, "m2")));
    const EngineResult resPublishBadRaw =
        engine.publishVersion(strProject, strPkgFrz, 2, "m2", "frz-key-2");
    check(resPublishBadRaw.m_nStatus == 409 &&
              resPublishBadRaw.m_jsBody["error"].value("code", std::string()) == "invalid_state",
          "B5-6.4-04 冻结：改变 raw 的新发布 -> 409 invalid_state（实际 " +
              std::to_string(resPublishBadRaw.m_nStatus) + " " +
              sp::dumpJson(resPublishBadRaw.m_jsBody) + "）");
    check(packageVersionStateForTest(engine, strPkgFrz, 2) == "DRAFT",
          "B5-6.4-04 冻结：被拒的发布没有推进版本状态");

    // 相同 raw、只加 annotation 条目 -> 允许发布。
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(strPkgFrz, 3,
                                             fnVersionJson(strPkgFrz, 3, 1, "DRAFT", jsRaw3, "m3")));
    const EngineResult resPublishSameRaw =
        engine.publishVersion(strProject, strPkgFrz, 3, "m3", "frz-key-3");
    check(resPublishSameRaw.m_nStatus == 200,
          "B5-6.4-04 冻结：相同 raw 允许改 annotation/元数据并发布（实际 " +
              std::to_string(resPublishSameRaw.m_nStatus) + " " +
              sp::dumpJson(resPublishSameRaw.m_jsBody) + "）");

    // 坏工作区记录：fail-closed 503，且不写任何版本状态。
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationWorkspace(strProject, strPkgFrz), "{not-json"),
          "B5-6.4-04 冻结：写入不可解析的工作区记录");
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(strPkgFrz, 4,
                                             fnVersionJson(strPkgFrz, 4, 3, "DRAFT", jsRaw1, "m4")));
    const EngineResult resPublishBadWorkspace =
        engine.publishVersion(strProject, strPkgFrz, 4, "m4", "frz-key-4");
    check(resPublishBadWorkspace.m_nStatus == 503 &&
              resPublishBadWorkspace.m_jsBody["error"].value("code", std::string()) ==
                  "database_unavailable",
          "B5-6.4-04 冻结：坏工作区记录 fail-closed 503（不当成没有工作区）");
    check(packageVersionStateForTest(engine, strPkgFrz, 4) == "DRAFT",
          "B5-6.4-04 冻结：坏工作区下没有推进版本状态");

    // ---- ② 没有工作区的普通包：发布规则不变 ----
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageMeta(
                                              strPkgPlain,
                                              fnPackageJson(strPkgPlain, strProject, 2, 0))),
              "plain pkg")
              .value("ok", false),
          "B5-6.4-04 冻结：普通包记录写入");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageVersion(
                                              strPkgPlain, 1,
                                              fnVersionJson(strPkgPlain, 1, 0, "DRAFT", jsRaw2, "p1"))),
              "plain v1")
              .value("ok", true),
          "B5-6.4-04 冻结：普通包写入草稿版本 1");
    const EngineResult resPublishPlain =
        engine.publishVersion(strProject, strPkgPlain, 1, "p1", "frz-plain-1");
    check(resPublishPlain.m_nStatus == 200,
          "B5-6.4-04 冻结：没有工作区的普通包发布规则不变（实际 " +
              std::to_string(resPublishPlain.m_nStatus) + " " +
              sp::dumpJson(resPublishPlain.m_jsBody) + " pkg=" +
              sp::dumpJson(sp::parseJsonStrict(
                  pMeta->getGeneric(MetaState::cfMeta(), keyPackageMeta(strPkgPlain)).value_or("{}"),
                  "plain pkg raw")) +
              " ver=" +
              sp::dumpJson(sp::parseJsonStrict(
                  pMeta->getGeneric(MetaState::cfMeta(), keyPackageVersion(strPkgPlain, 1))
                      .value_or("{}"),
                  "plain ver raw")) +
              "）");

    // ---- ③ 建立工作区前核验来源 raw 摘要 ----
    const auto fnPrepareCmd = [&](const std::string &strOp, const std::string &strPackageId,
                                  const std::string &strTaskId, const std::string &strRawDigest,
                                  const std::string &strKey, const std::string &strResponse) {
        AnnotationWorkspaceRecord workspace;
        workspace.m_strProjectId = strProject;
        workspace.m_strPackageId = strPackageId;
        workspace.m_u64SourceVersion = 1;
        workspace.m_strRawDigest = strRawDigest;
        workspace.m_strPrepState = "QUEUED";
        workspace.m_strTaskId = strTaskId;
        sp::Json jsCmd = {{"op", strOp},
                          {"project_id", strProject},
                          {"package_id", strPackageId},
                          {"task_id", strTaskId},
                          {"task_json",
                           sp::dumpJson(sp::Json{{"task_id", strTaskId}, {"state", "QUEUED"}})},
                          {"workspace_json", encodeAnnotationWorkspace(workspace)},
                          {"raw_digest", strRawDigest},
                          {"idempotency_key", strKey},
                          {"idempotency_fingerprint", "fp-" + strKey},
                          {"idempotency_response", strResponse}};
        return sp::dumpJson(cmd::withCommandVersion(jsCmd));
    };
    const auto fnWorkspaceRaw = [&](const std::string &strPackageId) {
        const auto optRaw = pMeta->getGeneric(MetaState::cfMeta(),
                                              keyAnnotationWorkspace(strProject, strPackageId));
        if (!optRaw.has_value()) {
            return std::string("<none>");
        }
        const auto optWorkspace = decodeAnnotationWorkspace(*optRaw);
        return optWorkspace.has_value() ? optWorkspace->m_strRawDigest : std::string("<bad>");
    };

    // 包头 = 版本 2（raw H2），陈旧的准备携带 H1 -> 409 invalid_state 且不建立工作区。
    check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkgPrep),
                            fnPackageJson(strPkgPrep, strProject, 3, 2)),
          "B5-6.4-04 冻结：准备包记录（发布头 = 2）");
    for (uint64_t u64Version : {1ULL, 2ULL}) {
        check(sp::parseJsonStrict(
                  applyCommandForTest(engine, cmd::encodePutPackageVersion(
                                                  strPkgPrep, u64Version,
                                                  fnVersionJson(strPkgPrep, u64Version, 0, "PUBLISHED",
                                                                u64Version == 1 ? jsRaw1 : jsRaw2,
                                                                u64Version == 1 ? "h1" : "h2"))),
                  "prep version")
                  .value("ok", true),
              "B5-6.4-04 冻结：准备包写入已发布版本 " + std::to_string(u64Version));
    }
    const std::string strStalePrepare =
        fnPrepareCmd(cmd::kPrepareAnnotationV2, strPkgPrep, "task-prep-stale", strH1, "",
                     "{}");
    check(sp::parseJsonStrict(strStalePrepare, "prep cmd")
              .value("cv", 0ULL) == cmd::kWorkspaceFreezeCommandVersion,
          "B5-6.4-04 冻结：prepare_annotation_v2 固定在 cv=3");
    const sp::Json jsStalePrepare = sp::parseJsonStrict(
        applyCommandForTest(engine, strStalePrepare), "prep stale");
    check(!jsStalePrepare.value("ok", true) &&
              jsStalePrepare.value("code", std::string()) == "invalid_state",
          "B5-6.4-04 冻结：陈旧准备（来源 raw 已不是发布头）-> 409 invalid_state");
    check(fnWorkspaceRaw(strPkgPrep) == "<none>",
          "B5-6.4-04 冻结：被拒的准备不留下工作区（不建立坏工作区）");

    // 用当前发布头的 raw 摘要重发 -> 建立工作区，固定来源 = H2。
    const sp::Json jsFreshPrepare = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            fnPrepareCmd(cmd::kPrepareAnnotationV2, strPkgPrep,
                                         "task-prep-fresh", strH2, "", "{}")),
        "prep fresh");
    check(jsFreshPrepare.value("ok", false), "B5-6.4-04 冻结：来源与发布头一致的准备成功");
    check(fnWorkspaceRaw(strPkgPrep) == strH2, "B5-6.4-04 冻结：工作区固定来源为当前发布头 raw");

    // 已存在工作区不改固定来源：再发一条带其它摘要的准备，只返回既有状态。
    const sp::Json jsExistingPrepare = sp::parseJsonStrict(
        applyCommandForTest(engine, fnPrepareCmd(cmd::kPrepareAnnotationV2, strPkgPrep,
                                                 "task-prep-other", strH1, "", "{}")),
        "prep existing");
    check(jsExistingPrepare.value("ok", false) &&
              jsExistingPrepare.value("response", sp::Json::object()).value("task_id", std::string()) ==
                  "task-prep-fresh",
          "B5-6.4-04 冻结：已有工作区时返回既有状态（不新建任务）");
    check(fnWorkspaceRaw(strPkgPrep) == strH2, "B5-6.4-04 冻结：已有工作区不改固定来源");

    // ---- ④ 幂等重放先于来源核验 ----
    check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkgReplay),
                            fnPackageJson(strPkgReplay, strProject, 3, 1)),
          "B5-6.4-04 冻结：重放包记录（发布头 = 1）");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageVersion(
                                              strPkgReplay, 1,
                                              fnVersionJson(strPkgReplay, 1, 0, "PUBLISHED", jsRaw1,
                                                            "r1"))),
              "replay version 1")
              .value("ok", true),
          "B5-6.4-04 冻结：重放包写入已发布版本 1");
    const std::string strReplayCmd =
        fnPrepareCmd(cmd::kPrepareAnnotationV2, strPkgReplay, "task-replay", strH1, "replay-key-1",
                     sp::dumpJson(sp::Json{{"marker", "cached"}}));
    const sp::Json jsFirstPrepare =
        sp::parseJsonStrict(applyCommandForTest(engine, strReplayCmd), "replay first");
    check(jsFirstPrepare.value("ok", false), "B5-6.4-04 冻结：首次准备成功");
    // 发布头推进到 raw H2 之后再重放同一条命令：必须返回缓存结果而不是 409。
    check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkgReplay),
                            fnPackageJson(strPkgReplay, strProject, 3, 2)),
          "B5-6.4-04 冻结：重放包发布头推进到 2（raw H2）");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageVersion(
                                              strPkgReplay, 2,
                                              fnVersionJson(strPkgReplay, 2, 0, "PUBLISHED", jsRaw2,
                                                            "r2"))),
              "replay version 2")
              .value("ok", true),
          "B5-6.4-04 冻结：重放包写入已发布版本 2（raw H2）");
    const sp::Json jsReplayed =
        sp::parseJsonStrict(applyCommandForTest(engine, strReplayCmd), "replay again");
    check(jsReplayed.value("ok", false) &&
              jsReplayed.value("response", sp::Json::object()).value("marker", std::string()) ==
                  "cached",
          "B5-6.4-04 冻结：同键同指纹重放返回原结果（核验不追溯拒绝已生效的命令）");

    // ---- ⑤ 历史 op 语义保留：旧 prepare_annotation / publish_version 不追溯核验 ----
    check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkgLegacy),
                            fnPackageJson(strPkgLegacy, strProject, 3, 2)),
          "B5-6.4-04 冻结：历史包记录（发布头 = 2）");
    for (uint64_t u64Version : {1ULL, 2ULL}) {
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(
                        strPkgLegacy, u64Version,
                        fnVersionJson(strPkgLegacy, u64Version, 0, "PUBLISHED",
                                      u64Version == 1 ? jsRaw1 : jsRaw2, u64Version == 1 ? "l1" : "l2")));
    }
    const sp::Json jsLegacyPrepare = sp::parseJsonStrict(
        applyCommandForTest(engine, fnPrepareCmd(cmd::kPrepareAnnotation, strPkgLegacy,
                                                 "task-legacy", strH1, "", "{}")),
        "legacy prepare");
    check(jsLegacyPrepare.value("ok", false),
          "B5-6.4-04 冻结：历史 prepare_annotation 命令语义保留（不追溯核验，旧日志重放不被拒）");
    engine.stop();
}

// 标注租约的到期时间有确定性上界（配置上限 3600s + 1 分钟时钟余量）：命令可携带任意数值，
// 不设上界时一条领取就能把 episode 锁到任意远期。
// 判别性：去掉上界 → "超上限被拒"断言失败（旧行为是写入远期到期时间）。
void testAnnotationLeaseExpiryUpperBound(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathLease = pathRoot / "annotation-lease-bound";
    fs::remove_all(pathLease);
    DistributedEngine engine(unitNodeConfig(pathLease));
    check(engine.start(), "租约上界：引擎启动");
    waitEngineLeader(engine, "租约上界");

    const std::string strProject = "proj-lease";
    const std::string strPackage = "pkg-lease";
    const int64_t i64Now = 3000000;
    const int64_t i64MaxMs = 3600LL * 1000 + 60LL * 1000;
    const std::string strLease = sp::sha256Hex("lease-a");

    const sp::Json jsClaimOk = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimAnnotationEpisode(
                                        strProject, strPackage, 0, "user-a", strLease,
                                        i64Now + 60000, i64Now, "{}")),
        "claim ok");
    check(jsClaimOk.value("ok", false), "租约上界：正常租约领取成功");
    const sp::Json jsClaimOver = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimAnnotationEpisode(
                                        strProject, strPackage, 1, "user-b", strLease,
                                        i64Now + i64MaxMs + 1, i64Now, "{}")),
        "claim over");
    check(!jsClaimOver.value("ok", true) &&
              jsClaimOver.value("code", std::string()) == "invalid_request" &&
              jsClaimOver.value("message", std::string()).find("上限") != std::string::npos,
          "租约上界：领取的到期时间超过上限 -> invalid_request");
    // 续租同样受限。
    const sp::Json jsRenewOver = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeRenewAnnotationLease(
                                        strProject, strPackage, 0, strLease,
                                        i64Now + i64MaxMs + 1, i64Now)),
        "renew over");
    check(!jsRenewOver.value("ok", true) &&
              jsRenewOver.value("code", std::string()) == "invalid_request",
          "租约上界：续租的到期时间超过上限 -> invalid_request");
    // 恰好等于上界仍通过（判据是"超过"而不是"达到"）。
    const sp::Json jsRenewMax = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeRenewAnnotationLease(
                                        strProject, strPackage, 0, strLease,
                                        i64Now + i64MaxMs, i64Now)),
        "renew max");
    check(jsRenewMax.value("ok", false), "租约上界：恰好等于上限的续租通过");
    engine.stop();
}

// 质量工作流开启后的标注侧门控（claim / 修改）：
//   - 未带 request_authorization 的旧界面 -> workflow_upgrade_required；
//   - 自动检查/待审核期间标注只读 -> invalid_state；
//   - 退回给他人且对方仍有标注权限 -> assigned_to_other（只有对方失去权限才放行）；
//   - 审核用途的领取只接受待审/待确认/已通过三类状态。
// 关闭质量工作流时不施加这些门（旧集群行为不变）。
void testAnnotationWorkflowGates(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-wfgate";
    const std::string strPackage = "pkg-wfgate";
    const std::string strUser = "annotator-wfgate";
    const std::string strOther = "annotator-other";
    const std::string strDigest = sp::sha256Hex("wf-gate-lease");
    const int64_t i64NowMs = 1780000000000;

    fs::remove_all(pathRoot / "workflow-gates");
    sp::Config config = makeEngineConfig(pathRoot / "workflow-gates");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "工作流门控：引擎启动");
    waitEngineLeader(engine, "工作流门控");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(strProject, sp::dumpJson({{"project_id", strProject}, {"project_name", "gate"}})),
          "工作流门控：项目");
    // apply 期的请求鉴权会重读用户、会话与项目授权，夹具必须建真实主体。
    const auto [strUserIdReal, strSession] = seedAdminAndSession(
        engine, strUser, strUser, i64NowMs - 1000, i64NowMs + 3600000);
    const std::string strOtherSession = sp::sha256Hex("ws-" + strOther);
    check(sp::parseJsonStrict(applyCommandForTest(engine, cmd::encodeCreateWebUser(
        strOther, strOther, strOther, "unused-hash", strOther, i64NowMs - 1000)),
        "create other").value("ok", false), "工作流门控：创建接收人");
    check(sp::parseJsonStrict(applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strOtherSession, strOther, "", "browser", "metadata", i64NowMs - 1000,
        i64NowMs + 3600000, sp::sha256Hex("csrf-" + strOther))), "create other session").value("ok", false),
        "工作流门控：接收人会话");

    const std::string strFlowKey = workflow::key(strProject, strPackage, 0);
    auto fnSetFlow = [&](const std::string &strState, const std::string &strAssignee) {
        sp::Json jsFlow = {{"project_id", strProject}, {"package_id", strPackage},
            {"episode_index", 0}, {"state", strState}, {"revision", 1}, {"round", 1}};
        if (!strAssignee.empty()) jsFlow["assignee_id"] = strAssignee;
        check(pMeta->putGeneric(MetaState::cfMeta(), strFlowKey, sp::dumpJson(jsFlow)),
              "工作流门控：写入流状态 " + strState);
    };
    auto fnClaim = [&](const std::string &strUserId, const std::string &strPurpose, bool bWithActor) {
        sp::Json jsCmd = sp::parseJsonStrict(cmd::encodeClaimAnnotationEpisode(
            strProject, strPackage, 0, strUserId, strDigest, i64NowMs + 90000, i64NowMs,
            encodeAnnotationEpisode(AnnotationEpisodeRecord())), "claim command");
        if (bWithActor) {
            jsCmd["request_authorization"] = {{"project_id", strProject}, {"user_id", strUserId},
                {"session_digest", strUserId == strOther ? strOtherSession : strSession},
                {"permission", "annotation.edit"}, {"purpose", strPurpose}, {"now_ms", i64NowMs}};
        }
        return sp::parseJsonStrict(applyCommandForTest(engine, sp::dumpJson(jsCmd)), "claim result");
    };
    auto fnPutDraft = [&](const std::string &strUserId) {
        sp::Json jsCmd = sp::parseJsonStrict(cmd::encodePutAnnotationDraft(
            strProject, strPackage, 0, strDigest, 0, "[]", "", i64NowMs + 1000), "draft command");
        jsCmd["request_authorization"] = {{"project_id", strProject}, {"user_id", strUserId},
            {"session_digest", strSession},
            {"permission", "annotation.edit"}, {"now_ms", i64NowMs}};
        return sp::parseJsonStrict(applyCommandForTest(engine, sp::dumpJson(jsCmd)), "draft result");
    };

    // 1) 功能关闭：旧界面（不带 request_authorization）照常可领；门控全部不生效。
    fnSetFlow("QC_RUNNING", "");
    const sp::Json jsOff = fnClaim(strUser, "annotation", false);
    check(jsOff.value("ok", false), "关闭工作流：不带鉴权上下文的旧界面仍可领取");

    // 2) 功能开启：无鉴权上下文 -> 必须先升级界面。
    check(workflow::enabled(*pMeta) == false, "工作流默认关闭");
    check(pMeta->putGeneric(MetaState::cfMeta(), workflow::kFeature,
          sp::dumpJson({{"enabled", true}, {"created_at", "2026-05-28T00:00:00Z"}})),
          "工作流门控：启用功能");
    fnSetFlow("QC_RUNNING", "");
    check(fnClaim(strUser, "annotation", false).value("code", "") == "workflow_upgrade_required",
          "开启工作流：旧界面领取被要求升级");

    // 3) 自动检查/待审核期间标注只读。
    for (const std::string strState : {"QC_QUEUED", "QC_RUNNING", "QC_FAILED", "AWAITING_REVIEW",
                                       "NEEDS_CONFIRMATION"}) {
        fnSetFlow(strState, "");
        { const sp::Json jsGot = fnClaim(strUser, "annotation", true);
          check(jsGot.value("code", "") == "invalid_state",
              "开启工作流：" + strState + " 期间标注领取被拒（got " + jsGot.dump() + "）"); }
    }
    // 4) 可标注状态放行。
    for (const std::string strState : {"UNSUBMITTED", "RETURNED", "APPROVED"}) {
        fnSetFlow(strState, "");
        check(fnClaim(strUser, "annotation", true).value("ok", false),
              "开启工作流：" + strState + " 状态允许标注领取");
    }

    // 5) 退回给他人：对方仍有权限 -> assigned_to_other；对方失去权限 -> 放行。
    WebUserProjectRecord grant; grant.m_strUserId = strOther; grant.m_strProjectId = strProject;
    grant.m_jsPermissions = sp::Json::array({"data.read", "annotation.edit"}); grant.m_bCanWrite = true;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strOther, strProject),
          encodeUserProject(grant)), "工作流门控：接收人标注授权");
    fnSetFlow("RETURNED", strOther);
    check(fnClaim(strUser, "annotation", true).value("code", "") == "assigned_to_other",
          "退回给他人且其仍有标注权限：其他人领取被拒");
    grant.m_jsPermissions = sp::Json::array({"data.read"}); grant.m_bCanWrite = false;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strOther, strProject),
          encodeUserProject(grant)), "工作流门控：收回接收人标注权限");
    check(fnClaim(strUser, "annotation", true).value("ok", false),
          "接收人失去标注权限后退回任务可被他人接管");

    // 6) 草稿修改同样受状态门控（自动检查期间只读）。
    fnSetFlow("QC_RUNNING", "");
    check(fnPutDraft(strUser).value("code", "") == "invalid_state",
          "开启工作流：自动检查期间保存草稿被拒");
    fnSetFlow("RETURNED", "");
    check(fnPutDraft(strUser).value("ok", false), "开启工作流：退回状态可保存草稿");

    // 7) 审核用途领取只接受待审/待确认/已通过。
    fnSetFlow("RETURNED", "");
    check(fnClaim(strUser, "review", true).value("code", "") == "invalid_state",
          "审核领取：退回状态不能以审核用途领取");
    for (const std::string strState : {"AWAITING_REVIEW", "NEEDS_CONFIRMATION", "APPROVED"}) {
        fnSetFlow(strState, "");
        check(fnClaim(strUser, "review", true).value("ok", false),
              "审核领取：" + strState + " 允许审核领取");
    }
}

// 新版项目配置提交（§4.2）：Leader 组装 cv=10 命令，apply 冻结配置与任务身份。
//
// 判别性：撤销 Leader 的新版分支后，提交仍是 cv=7 的 submit_annotation_episode_v2，
// 命令版本水位不会到 10，流转与任务也不会带 quality_mode/required_capabilities。
void testAnnotationQualitySubmissionFreeze(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-qsubmit";
    const std::string strPackage = "pkg-qsubmit";
    const std::string strUser = "user-qsubmit";
    const std::string strLeaseToken = "lease-qsubmit";
    const std::string strLeaseDigest = sp::sha256Hex(strLeaseToken);
    // 租约与提交命令的 now_ms 都取真实时钟，固定常量会让租约在测试机上已过期。
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    fs::remove_all(pathRoot / "quality-submit");
    DistributedEngine engine(unitNodeConfig(pathRoot / "quality-submit"));
    check(engine.start(), "新版提交：引擎启动");
    waitEngineLeader(engine, "新版提交");
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->putProject(strProject,
                            sp::dumpJson({{"project_id", strProject}, {"project_name", "qsubmit"}})),
          "新版提交：项目");
    const auto [strUserId, strSession] =
        seedAdminAndSession(engine, strUser, strUser, i64NowMs - 1000, i64NowMs + 3600000);
    (void)strUserId;

    // 已发布版本 1（原始映射）；提交在其上合并标注条目并发布版本 2。
    sp::Json jsEntries = sp::Json::array(
        {{{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-raw-qsubmit"}}});
    const std::string strRawDigest = sp::rawMappingDigest(jsEntries);
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodePutPackageMeta(
                                      strPackage,
                                      sp::dumpJson({{"package_id", strPackage},
                                                    {"project_id", strProject},
                                                    {"next_version", 2},
                                                    {"latest_version", 1},
                                                    {"created_at", "2026-11-11T00:00:00Z"}}))),
              "qsubmit pkg")
              .value("ok", false),
          "新版提交：包记录");
    check(sp::parseJsonStrict(
              applyCommandForTest(
                  engine,
                  cmd::encodePutPackageVersion(
                      strPackage, 1,
                      sp::dumpJson({{"package_id", strPackage},
                                    {"version", 1},
                                    {"state", "PUBLISHED"},
                                    {"created_at", "2026-11-11T00:00:00Z"},
                                    {"published_at", "2026-11-11T00:00:00Z"},
                                    {"manifest", {{"metadata", sp::Json::object()},
                                                  {"entries", jsEntries}}}}))),
              "qsubmit ver")
              .value("ok", true),
          "新版提交：版本 1");
    AnnotationWorkspaceRecord workspace;
    workspace.m_strProjectId = strProject;
    workspace.m_strPackageId = strPackage;
    workspace.m_u64SourceVersion = 1;
    workspace.m_strRawDigest = strRawDigest;
    workspace.m_strPrepState = "READY";
    workspace.i64UpdatedAtMs = i64NowMs;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProject, strPackage),
                            encodeAnnotationWorkspace(workspace)),
          "新版提交：工作区 READY");
    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackage;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 1;
    episode.m_u64DraftRevision = 0;
    episode.m_strDraftJson = "[]";
    episode.m_strLeaseUserId = strUser;
    episode.m_strLeaseTokenDigest = strLeaseDigest;
    episode.i64LeaseExpiresMs = i64NowMs + 3600000;
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationEpisode(strProject, strPackage, 0),
                            encodeAnnotationEpisode(episode)),
          "新版提交：episode 租约");

    // 项目激活：启用一份模式与版本齐全的不可变配置（记录形状与 apply 写入一致）。
    const sp::Json jsQualityConfig = {
        {"mode", workflow::kQualityModeAnnotatedMultimodalV1},
        {"rules_version", "rules_v1"},
        {"extractor_version", "extractor_v1"},
        {"report_schema_version", "2"},
        {"mapping_version", "mapping_v1"},
        {"labels", sp::Json::array()},
        {"layout", {{"cameras", sp::Json::array(
                         {{{"role", "top"}, {"file", "observation.images.top"}}})},
                    {"arms", sp::Json::object()},
                    {"grippers", sp::Json::object()}}},
        {"robot", {{"version", "robot02_v3"}}},
        {"time", {{"clock_source", "host"}}},
        {"thresholds", {{"candidate", 0.5}}},
        {"training", {{"camera_usage", "all"}}},
        {"evidence", {{"chunk_bytes", 1048576}}}};
    const std::string strConfigDigest = workflow::projectConfigDigest(jsQualityConfig);
    const std::string strConfigId = strConfigDigest.substr(0, 32);
    check(pMeta->putGeneric(
              MetaState::cfMeta(), workflow::projectConfigKey(strProject, strConfigId),
              sp::dumpJson({{"schema_version", 1}, {"project_id", strProject},
                            {"config_id", strConfigId}, {"config_digest", strConfigDigest},
                            {"config", jsQualityConfig},
                            {"created_at", "2026-11-11T00:00:00Z"}, {"created_by", strUser}})),
          "新版提交：项目质量配置");
    check(pMeta->putGeneric(
              MetaState::cfMeta(), workflow::activationKey(strProject),
              sp::dumpJson({{"schema_version", 1}, {"project_id", strProject}, {"enabled", true},
                            {"revision", 1}, {"config_id", strConfigId},
                            {"config_digest", strConfigDigest},
                            {"updated_at", "2026-11-11T00:00:00Z"}, {"updated_by", strUser}})),
          "新版提交：项目激活");

    const EngineResult resSubmit = engine.annotationSubmit(
        strProject, strPackage, 0, strLeaseToken, 0, 1, "idem-quality-submit",
        sp::Json::object(), strUser, sp::Json{{"session_digest", strSession}});
    check(resSubmit.m_nStatus == 201,
          "新版提交：启用配置后提交 201（实际 " + std::to_string(resSubmit.m_nStatus) + " " +
              resSubmit.m_jsBody.dump() + "）");
    check(pMeta->maxCommandVersion() == cmd::kStateConsistencyCommandVersion,
          "新版提交：主提交命令使用 cv=26（实际水位 " +
              std::to_string(pMeta->maxCommandVersion()) + "）");
    check(resSubmit.m_jsBody.value("generation", 0ULL) == 1ULL &&
              resSubmit.m_jsBody.value("quality_mode", "") ==
                  workflow::kQualityModeAnnotatedMultimodalV1 &&
              resSubmit.m_jsBody.value("quality_config_id", "") == strConfigId &&
              resSubmit.m_jsBody.value("quality_config_digest", "") == strConfigDigest,
          "新版提交：提交响应回带冻结身份");
    const sp::Json jsFlow = workflow::read(*pMeta, workflow::key(strProject, strPackage, 0));
    check(jsFlow.value("quality_mode", "") == workflow::kQualityModeAnnotatedMultimodalV1 &&
              jsFlow.value("quality_config_id", "") == strConfigId &&
              jsFlow.value("quality_config_digest", "") == strConfigDigest &&
              jsFlow.value("quality_report_schema_version", "") == "2" &&
              jsFlow.value("generation", 0ULL) == 1ULL && jsFlow.value("attempt", 0) == 1,
          "新版提交：流转冻结配置与 generation（got " + jsFlow.dump() + "）");
    const auto optTask = pMeta->getConversion(jsFlow.value("task_id", ""));
    check(optTask.has_value(), "新版提交：质检任务已入队");
    const sp::Json jsTask = sp::parseJsonStrict(*optTask, "qsubmit task");
    const sp::Json jsCaps = jsTask.value("required_capabilities", sp::Json::object());
    check(jsTask.value("quality_mode", "") == workflow::kQualityModeAnnotatedMultimodalV1 &&
              jsTask.value("quality_config_digest", "") == strConfigDigest &&
              jsTask.value("quality_generation", 0ULL) == 1ULL &&
              jsTask.value("quality_attempt", 0ULL) == 1ULL &&
              jsCaps.value("converter", "") == "lerobot-event-qc" &&
              jsCaps.value("modes", sp::Json::array()) ==
                  sp::Json::array({workflow::kQualityModeAnnotatedMultimodalV1}) &&
              jsCaps.value("report_schema_versions", sp::Json::array()) ==
                  sp::Json::array({"2"}) &&
              jsCaps.value("qc_rule_versions", sp::Json::array()) ==
                  sp::Json::array({"rules_v1"}) &&
              jsCaps.value("extractor_versions", sp::Json::array()) ==
                  sp::Json::array({"extractor_v1"}),
          "新版提交：任务冻结配置并声明能力要求（got " + jsTask.dump() + "）");
    check(engine.getVersion(strProject, strPackage, 2).m_nStatus == 200,
          "新版提交：标注版本 2 已发布");
    engine.stop();
}

// 已存储的畸形 Manifest 是确定性的业务拒绝，不得触发 Raft apply fail-stop。
void testMalformedAnnotationManifestDoesNotHalt(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-malformed";
    const std::string strPackage = "pkg-malformed";
    const std::string strLeaseDigest = sp::sha256Hex("malformed-lease");
    const int64_t i64NowMs = 1780000000000;
    fs::remove_all(pathRoot / "annotation-malformed");
    DistributedEngine engine(makeEngineConfig(pathRoot / "annotation-malformed"));
    check(engine.start(), "畸形 Manifest：引擎启动");
    waitEngineLeader(engine, "畸形 Manifest");
    MetaState *pMeta = metaStateForTest(engine);
    const std::string strPackageJson = sp::dumpJson({
        {"package_id", strPackage}, {"project_id", strProject},
        {"next_version", 2}, {"latest_version", 1}, {"created_at", "2026-10-26T00:00:00Z"}});
    (void)applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackage, strPackageJson));
    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackage;
    episode.m_u64PublishedVersion = 1;
    episode.m_strLeaseUserId = "user-malformed";
    episode.m_strLeaseTokenDigest = strLeaseDigest;
    episode.i64LeaseExpiresMs = i64NowMs + 90000;
    const std::string strEpisode = encodeAnnotationEpisode(episode);
    check(pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackage, 0),
                            strEpisode), "畸形 Manifest：写入有效租约");
    const std::string strSubmit = cmd::encodeSubmitAnnotationEpisode(
        strProject, strPackage, 0, strLeaseDigest, 0, 1, 1, "expected-raw",
        "ann/v2.jsonl", "", "", "user-malformed", "blob", 1, "sha",
        "2026-10-26T00:00:00Z", "2026-10-26T00:00:00Z", "submission", 100,
        "bad-submit-key", "bad-fingerprint", i64NowMs, i64NowMs);
    sp::Json jsReviewSubmit = sp::parseJsonStrict(strSubmit);
    jsReviewSubmit["review_json"] = "{}";
    const std::string strSubmitWithReview = sp::dumpJson(jsReviewSubmit);
    const std::string strPrepare = sp::dumpJson(cmd::withCommandVersion({
        {"op", cmd::kPrepareAnnotationV2}, {"project_id", strProject}, {"package_id", strPackage},
        {"task_id", "bad-task"}, {"task_json", "{}"}, {"workspace_json", "{}"},
        {"raw_digest", "expected-raw"}, {"idempotency_key", "bad-prepare-key"}}));
    for (const std::string &strManifest : std::vector<std::string>{
             "[]", "{}", "{\"entries\":null}", "{\"entries\":{}}",
             "{\"entries\":[null]}", "{\"entries\":[{\"role\":[],\"path\":[]}]}",
             "{\"entries\":[{\"role\":\"raw\",\"path\":[],\"blob_id\":\"b\"}]}",
             "{\"entries\":[{\"role\":\"raw\",\"path\":\"a\",\"blob_id\":[]}]}"}) {
        const sp::Json jsVersion = {{"package_id", strPackage}, {"version", 1},
            {"state", "PUBLISHED"}, {"created_at", "2026-10-26T00:00:00Z"},
            {"manifest", sp::parseJsonStrict(strManifest)}};
        check(pMeta->putPackageVersion(strPackage, 1, sp::dumpJson(jsVersion)),
              "畸形 Manifest：注入损坏的存量记录");
        for (const std::string &strCommand : {strPrepare, strSubmit, strSubmitWithReview}) {
            const sp::Json jsResult = sp::parseJsonStrict(applyCommandForTest(engine, strCommand));
            check(!jsResult.value("ok", true) && jsResult.value("code", "") == "invalid_manifest",
                  "畸形 Manifest：prepare/submit 返回 invalid_manifest: " + strManifest);
            std::string strDetail;
            check(engine.ready(strDetail), "畸形 Manifest：业务拒绝后节点仍 ready: " + strDetail);
        }
        const EngineResult resCapability = engine.annotationCapability(strProject, strPackage, 1, true);
        check(resCapability.m_nStatus == 200 && !resCapability.m_jsBody.value("enabled", true) &&
                  !resCapability.m_jsBody.value("reason", std::string()).empty(),
              "畸形 Manifest：公开能力接口返回 disabled 与原因");
        check(pMeta->getGeneric(MetaState::cfMeta(), keyPackageMeta(strPackage)) == strPackageJson &&
                  pMeta->getGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackage, 0)) == strEpisode,
              "畸形 Manifest：失败未修改包头、草稿或租约");
        check(!pMeta->getPackageVersion(strPackage, 2).has_value() &&
                  !pMeta->getIdempotencyRecord(strProject, "bad-submit-key").has_value() &&
                  !pMeta->getGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProject, strPackage)).has_value(),
              "畸形 Manifest：未创建版本、幂等成功结果或工作区");
    }
}

// ---- SR1110-R04：审核历史分页只越过已消费记录（方案 §6） ----

// 用例共用的分页走查：按 next_cursor 逐页请求，并断言游标序号严格推进。
// 游标载荷只用于测试断言，生产客户端不得解析（docs/api.md 的不透明游标约定）。
struct ReviewPaginationWalk {
    bool m_bOk = true;
    int m_nPages = 0;
    std::vector<uint64_t> m_vSeqs;     // 逐页合并后的 review_seq（按返回顺序）
    std::vector<size_t> m_vPageSizes;  // 每页 items 条数
    std::string m_strFailure;          // 首个失败说明（成功时为空）
};

inline std::string reviewSeqListForTest(const std::vector<uint64_t> &vSeqs) {
    std::string strOut;
    for (uint64_t u64Seq : vSeqs) {
        if (!strOut.empty()) {
            strOut += ",";
        }
        strOut += std::to_string(u64Seq);
    }
    return strOut;
}

inline bool reviewCursorSeqForTest(const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                   const std::string &strCursor, uint64_t &u64SeqOut) {
    std::string strDecoded;
    if (!sp::base64UrlDecode(strCursor, strDecoded)) {
        return false;
    }
    const std::string strFilter = strPackageId + "|" + std::to_string(u64EpisodeIndex);
    const size_t nColon = strDecoded.find_last_of(':');
    if (nColon == std::string::npos || strDecoded.substr(0, nColon) != strFilter) {
        return false;
    }
    try {
        u64SeqOut = std::stoull(strDecoded.substr(nColon + 1));
    } catch (const std::exception &) {
        return false;
    }
    return true;
}

inline ReviewPaginationWalk walkAnnotationReviewsForTest(DistributedEngine &engine,
                                                         const std::string &strProject,
                                                         const std::string &strPackageId,
                                                         uint64_t u64EpisodeIndex, int nLimit) {
    ReviewPaginationWalk walk;
    std::string strCursor;
    uint64_t u64PrevCursorSeq = 0;
    for (int nPage = 0; nPage < 100; ++nPage) {
        const EngineResult res = engine.annotationListReviews(
            strProject, strPackageId, u64EpisodeIndex, nLimit, strCursor);
        if (res.m_nStatus != 200) {
            walk.m_bOk = false;
            walk.m_strFailure =
                "第 " + std::to_string(nPage + 1) + " 页返回 " + std::to_string(res.m_nStatus) +
                " " +
                res.m_jsBody.value("error", sp::Json::object()).value("code", std::string());
            return walk;
        }
        ++walk.m_nPages;
        const sp::Json jsItems = res.m_jsBody.value("items", sp::Json::array());
        walk.m_vPageSizes.push_back(jsItems.size());
        for (const sp::Json &jsItem : jsItems) {
            walk.m_vSeqs.push_back(jsItem.value("review_seq", 0ULL));
        }
        const sp::Json jsNext = res.m_jsBody.value("next_cursor", sp::Json());
        if (jsNext.is_null()) {
            return walk;
        }
        if (!jsNext.is_string()) {
            walk.m_bOk = false;
            walk.m_strFailure = "next_cursor 不是字符串";
            return walk;
        }
        const std::string strNext = jsNext.get<std::string>();
        uint64_t u64NextSeq = 0;
        if (!reviewCursorSeqForTest(strPackageId, u64EpisodeIndex, strNext, u64NextSeq)) {
            walk.m_bOk = false;
            walk.m_strFailure = "next_cursor 无法解析或与查询绑定不符";
            return walk;
        }
        // 严格推进：既不能重复（会原地打转），也不能超过最后已消费的序号（会漏记录）。
        if (u64NextSeq <= u64PrevCursorSeq) {
            walk.m_bOk = false;
            walk.m_strFailure = "next_cursor 序号未严格推进：" + std::to_string(u64NextSeq);
            return walk;
        }
        u64PrevCursorSeq = u64NextSeq;
        strCursor = strNext;
    }
    walk.m_bOk = false;
    walk.m_strFailure = "分页未在 100 页内终止";
    return walk;
}

// 直接写审核记录键值（不经提交命令）：本组用例只验证读取分页，损坏正文/损坏键
// 无法通过正常写入路径制造。vCorruptSeqs 中的序号写入非法 JSON 模拟正文损坏。
inline void seedAnnotationReviewsForTest(MetaState *pMeta, const std::string &strProject,
                                         const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                         const std::vector<uint64_t> &vSeqs,
                                         const std::vector<uint64_t> &vCorruptSeqs) {
    for (uint64_t u64Seq : vSeqs) {
        const bool bCorrupt = std::find(vCorruptSeqs.begin(), vCorruptSeqs.end(), u64Seq) !=
                              vCorruptSeqs.end();
        const std::string strValue =
            bCorrupt ? std::string("{\"review_seq\":")
                     : sp::dumpJson({{"review_id", "review-" + std::to_string(u64Seq)},
                                     {"project_id", strProject},
                                     {"package_id", strPackageId},
                                     {"episode_index", u64EpisodeIndex},
                                     {"review_seq", u64Seq},
                                     {"decision", "ACCEPT"}});
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                keyAnnotationReview(strProject, strPackageId, u64EpisodeIndex,
                                                    u64Seq),
                                strValue),
              "审核分页：写入 " + strPackageId + " 序号 " + std::to_string(u64Seq));
    }
}

// SR1110-R04：分页游标只越过**已消费**记录。判别性：恢复旧实现（游标 = 最后扫描到的
// 序号，含本页窥视但未返回的记录）后，序号 1、2、3 且 limit=1 的第一页游标会写成 2，
// 逐页合并得到 1、3——本用例的逐页断言立即失败。
void testAnnotationReviewPaginationConsumesOnlyReturnedRecords(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-revpage";
    const uint64_t u64Episode = 0;
    fs::remove_all(pathRoot / "review-pagination");
    DistributedEngine engine(makeEngineConfig(pathRoot / "review-pagination"));
    check(engine.start(), "审核分页：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);

    const auto fnWalk = [&](const std::string &strPackageId, int nLimit) {
        const ReviewPaginationWalk walk =
            walkAnnotationReviewsForTest(engine, strProject, strPackageId, u64Episode, nLimit);
        check(walk.m_bOk, strPackageId + " limit=" + std::to_string(nLimit) + " 分页走查：" +
                              walk.m_strFailure);
        return walk;
    };
    const auto fnExpectSeqs = [&](const ReviewPaginationWalk &walk,
                                  const std::vector<uint64_t> &vExpected,
                                  const std::string &strWhat) {
        check(walk.m_vSeqs == vExpected,
              strWhat + "（实际 " + reviewSeqListForTest(walk.m_vSeqs) + "）");
    };

    // ① 序号 1、2、3，limit=1：必须依次得到 1、2、3（旧实现返回 1、3）。
    const std::string strPkgSeq = "pkg-revpage-seq";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgSeq, u64Episode, {1, 2, 3}, {});
    {
        const EngineResult resFirst =
            engine.annotationListReviews(strProject, strPkgSeq, u64Episode, 1, "");
        uint64_t u64CursorSeq = 0;
        const bool bDecoded =
            resFirst.m_nStatus == 200 && resFirst.m_jsBody["next_cursor"].is_string() &&
            reviewCursorSeqForTest(strPkgSeq, u64Episode,
                                   resFirst.m_jsBody["next_cursor"].get<std::string>(),
                                   u64CursorSeq);
        check(resFirst.m_jsBody["items"].size() == 1 &&
                  resFirst.m_jsBody["items"][0].value("review_seq", 0ULL) == 1,
              "序号 1、2、3 + limit=1：首页只返回 1");
        check(bDecoded && u64CursorSeq == 1,
              "序号 1、2、3 + limit=1：首页 next_cursor 只推进到已返回的 1（不越过窥视的 2）");
    }
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgSeq, 1);
        fnExpectSeqs(walk, {1, 2, 3}, "序号 1、2、3 + limit=1：逐页依次返回 1、2、3");
        check(walk.m_nPages == 3, "序号 1、2、3 + limit=1：共 3 页");
        check(walk.m_vPageSizes == std::vector<size_t>{1, 1, 1},
              "序号 1、2、3 + limit=1：每页 1 条");
    }
    // ② limit=2：合并页等于预期有序集合，游标单调推进。
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgSeq, 2);
        fnExpectSeqs(walk, {1, 2, 3}, "序号 1、2、3 + limit=2：合并页等于 1、2、3");
        check(walk.m_nPages == 2 && walk.m_vPageSizes == std::vector<size_t>{2, 1},
              "序号 1、2、3 + limit=2：分两页 2+1");
    }
    // ③ 恰好一页：limit 不小于记录数时一次取完，next_cursor 为 null。
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgSeq, 3);
        fnExpectSeqs(walk, {1, 2, 3}, "序号 1、2、3 + limit=3：一页取完且有序列");
        check(walk.m_nPages == 1 && walk.m_vPageSizes == std::vector<size_t>{3},
              "序号 1、2、3 + limit=3：恰好一页");
    }
    // ④ 空集合。
    {
        const std::string strPkgEmpty = "pkg-revpage-empty";
        const ReviewPaginationWalk walk = fnWalk(strPkgEmpty, 1);
        check(walk.m_vSeqs.empty() && walk.m_nPages == 1 &&
                  walk.m_vPageSizes == std::vector<size_t>{0},
              "空集合 + limit=1：一页空 items，next_cursor 为 null");
    }
    // ⑤ 序号有间隙：只返回实际存在的序号，游标仍严格推进。
    const std::string strPkgGap = "pkg-revpage-gap";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgGap, u64Episode, {1, 3, 6}, {});
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgGap, 1);
        fnExpectSeqs(walk, {1, 3, 6}, "序号 1、3、6 + limit=1：按序返回 1、3、6");
        check(walk.m_nPages == 3, "序号 1、3、6 + limit=1：共 3 页");
    }
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgGap, 2);
        fnExpectSeqs(walk, {1, 3, 6}, "序号 1、3、6 + limit=2：合并页等于 1、3、6");
        check(walk.m_vPageSizes == std::vector<size_t>{2, 1},
              "序号 1、3、6 + limit=2：分两页 2+1");
    }
    // ⑥ 损坏正文位于页首：已消费的损坏记录可越过，后续合法记录不遗漏、不重复。
    const std::string strPkgCorruptHead = "pkg-revpage-corrupt-head";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgCorruptHead, u64Episode, {1, 2, 3}, {1});
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgCorruptHead, 1);
        fnExpectSeqs(walk, {2, 3}, "损坏正文在页首 + limit=1：返回 2、3，损坏的 1 被越过");
        check(walk.m_nPages == 2, "损坏正文在页首 + limit=1：共 2 页（不因损坏记录停滞）");
    }
    // ⑦ 损坏正文位于页边界：页满时损坏记录未被窥视消费，下一页仍以它推进后跳过。
    const std::string strPkgCorruptBoundary = "pkg-revpage-corrupt-boundary";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgCorruptBoundary, u64Episode, {1, 2, 3},
                                 {2});
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgCorruptBoundary, 1);
        fnExpectSeqs(walk, {1, 3}, "损坏正文在页边界 + limit=1：返回 1、3，损坏的 2 被越过");
        check(walk.m_nPages == 2, "损坏正文在页边界 + limit=1：共 2 页");
    }
    // ⑧ 连续损坏正文占满本页预算：允许空 items + 继续推进的 next_cursor；
    //    底层仍有数据时客户端必须继续翻页。
    const std::string strPkgCorruptRun = "pkg-revpage-corrupt-run";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgCorruptRun, u64Episode, {1, 2, 3, 4, 5},
                                 {1, 2, 3});
    {
        const EngineResult resEmpty =
            engine.annotationListReviews(strProject, strPkgCorruptRun, u64Episode, 2, "");
        uint64_t u64CursorSeq = 0;
        const bool bDecoded =
            resEmpty.m_nStatus == 200 && resEmpty.m_jsBody["next_cursor"].is_string() &&
            reviewCursorSeqForTest(strPkgCorruptRun, u64Episode,
                                   resEmpty.m_jsBody["next_cursor"].get<std::string>(),
                                   u64CursorSeq);
        check(resEmpty.m_nStatus == 200 && resEmpty.m_jsBody["items"].empty() &&
                  resEmpty.m_jsBody["next_cursor"].is_string(),
              "连续损坏正文 + limit=2：允许空 items 配合继续推进的 next_cursor");
        check(bDecoded && u64CursorSeq == 3,
              "连续损坏正文 + limit=2：空页游标推进到最后一条已消费的损坏记录（3）");
    }
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgCorruptRun, 2);
        fnExpectSeqs(walk, {4, 5}, "连续损坏正文 + limit=2：合并页返回 4、5 且无重复");
        check(walk.m_nPages == 2 && walk.m_vPageSizes == std::vector<size_t>{0, 2},
              "连续损坏正文 + limit=2：首屏空页 + 次页 4、5");
    }
    // ⑨ 底层扫描截断：本页不足 limit 条（损坏正文被消费）仍须给出 next_cursor。
    const std::string strPkgTruncated = "pkg-revpage-truncated";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgTruncated, u64Episode, {1, 2, 3, 4, 5},
                                 {2, 3});
    {
        const EngineResult resPartial =
            engine.annotationListReviews(strProject, strPkgTruncated, u64Episode, 3, "");
        check(resPartial.m_nStatus == 200 && resPartial.m_jsBody["items"].size() == 2 &&
                  resPartial.m_jsBody["next_cursor"].is_string(),
              "底层扫描截断 + limit=3：本页不足 limit 仍给出 next_cursor");
        const ReviewPaginationWalk walk = fnWalk(strPkgTruncated, 3);
        fnExpectSeqs(walk, {1, 4, 5}, "底层扫描截断 + limit=3：合并页等于 1、4、5");
        check(walk.m_nPages == 2 && walk.m_vPageSizes == std::vector<size_t>{2, 1},
              "底层扫描截断 + limit=3：分两页 2+1");
    }
    // ⑩ 全部记录损坏：越过到底后正常终止（next_cursor 为 null），不返回重复游标。
    const std::string strPkgAllCorrupt = "pkg-revpage-all-corrupt";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgAllCorrupt, u64Episode, {1, 2}, {1, 2});
    {
        const ReviewPaginationWalk walk = fnWalk(strPkgAllCorrupt, 1);
        check(walk.m_vSeqs.empty() && walk.m_nPages == 1 &&
                  walk.m_vPageSizes == std::vector<size_t>{0},
              "全部损坏正文 + limit=1：空 items 且 next_cursor 为 null（客户端据此终止）");
    }
    engine.stop();
}

// SR1110-R04：读取失败、损坏键、无法形成可推进游标与非法游标的处理。
// 计划要求：损坏键/无法推进的游标返回明确读取错误，绝不返回重复游标伪装成功。
void testAnnotationReviewPaginationReadErrors(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-revpage-err";
    const uint64_t u64Episode = 0;
    fs::remove_all(pathRoot / "review-pagination-errors");
    DistributedEngine engine(makeEngineConfig(pathRoot / "review-pagination-errors"));
    check(engine.start(), "审核分页错误：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);

    const auto fnErrorCode = [](const EngineResult &res) {
        return res.m_jsBody.value("error", sp::Json::object()).value("code", std::string());
    };

    // ⑪ 底层扫描读取失败：显式 503，不能返回空页伪装成功；失败只影响当次请求。
    const std::string strPkgFail = "pkg-revpage-readfail";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgFail, u64Episode, {1, 2}, {});
    pMeta->failNextScanForTest();
    {
        const EngineResult resFail =
            engine.annotationListReviews(strProject, strPkgFail, u64Episode, 1, "");
        check(resFail.m_nStatus == 503 && fnErrorCode(resFail) == "database_unavailable",
              "底层扫描读取失败：返回 503 database_unavailable（实际 " +
                  std::to_string(resFail.m_nStatus) + " " + fnErrorCode(resFail) + "）");
        check(!resFail.m_jsBody.contains("next_cursor"),
              "底层扫描读取失败：不返回 next_cursor（不能伪装成功）");
    }
    {
        const ReviewPaginationWalk walk =
            walkAnnotationReviewsForTest(engine, strProject, strPkgFail, u64Episode, 1);
        check(walk.m_bOk && walk.m_vSeqs == std::vector<uint64_t>{1, 2},
              "底层扫描读取失败只影响当次请求：重试后分页完整（" + walk.m_strFailure + "）");
    }
    // ⑫ 损坏键位于页首（无法解码序号）：返回明确读取错误。
    const std::string strPkgBadHead = "pkg-revpage-badkey-head";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgBadHead, u64Episode, {1}, {});
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationReviewPrefix(strProject, strPkgBadHead, u64Episode),
                            "{}"),
          "损坏键：写入短于 8 字节序号后缀的键");
    {
        const EngineResult resBadHead =
            engine.annotationListReviews(strProject, strPkgBadHead, u64Episode, 1, "");
        check(resBadHead.m_nStatus == 500 && fnErrorCode(resBadHead) == "internal_error",
              "损坏键在页首：返回明确读取错误 500 internal_error（实际 " +
                  std::to_string(resBadHead.m_nStatus) + " " + fnErrorCode(resBadHead) + "）");
    }
    // ⑬ 损坏键位于合法记录之后：翻到覆盖它的那一页必须报错，不能静默跳过。
    const std::string strPkgBadTail = "pkg-revpage-badkey-tail";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgBadTail, u64Episode, {1, 2, 3}, {});
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationReviewPrefix(strProject, strPkgBadTail, u64Episode) +
                                std::string(1, '\xff'),
                            "{}"),
          "损坏键：写入合法记录之后的损坏键");
    {
        const EngineResult resFirstOk =
            engine.annotationListReviews(strProject, strPkgBadTail, u64Episode, 2, "");
        check(resFirstOk.m_nStatus == 200 &&
                  resFirstOk.m_jsBody.value("items", sp::Json::array()).size() == 2 &&
                  resFirstOk.m_jsBody["next_cursor"].is_string(),
              "损坏键在合法记录之后：首页只返回合法记录 1、2 并给出下一页游标");
        if (resFirstOk.m_nStatus == 200 && resFirstOk.m_jsBody["next_cursor"].is_string()) {
            const EngineResult resBadTail = engine.annotationListReviews(
                strProject, strPkgBadTail, u64Episode, 2,
                resFirstOk.m_jsBody["next_cursor"].get<std::string>());
            check(resBadTail.m_nStatus == 500 && fnErrorCode(resBadTail) == "internal_error",
                  "损坏键在合法记录之后：扫描窗口覆盖到时返回明确读取错误（实际 " +
                      std::to_string(resBadTail.m_nStatus) + " " + fnErrorCode(resBadTail) + "）");
        }
    }
    // ⑭ 无法形成可推进游标：键布局损坏但末尾 8 字节可解码为已消费序号，底层仍有数据
    //    时既不能跳过也不能返回重复游标，必须报明确读取错误。
    const std::string strPkgNoAdvance = "pkg-revpage-no-advance";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgNoAdvance, u64Episode, {1}, {});
    for (const uint64_t u64KeySeq : {5ULL, 6ULL, 7ULL}) {
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                keyAnnotationReviewPrefix(strProject, strPkgNoAdvance, u64Episode) +
                                    encodeUint64(u64KeySeq) + encodeUint64(0),
                                "{}"),
              "无法推进游标：写入末尾序号为 0 的损坏键 " + std::to_string(u64KeySeq));
    }
    {
        const EngineResult resFirstAdvance =
            engine.annotationListReviews(strProject, strPkgNoAdvance, u64Episode, 1, "");
        check(resFirstAdvance.m_nStatus == 200 &&
                  resFirstAdvance.m_jsBody["next_cursor"].is_string(),
              "无法推进游标：首页仍能返回 1 并给出推进到 1 的游标");
        if (resFirstAdvance.m_nStatus == 200 &&
            resFirstAdvance.m_jsBody["next_cursor"].is_string()) {
            const EngineResult resStuck = engine.annotationListReviews(
                strProject, strPkgNoAdvance, u64Episode, 1,
                resFirstAdvance.m_jsBody["next_cursor"].get<std::string>());
            check(resStuck.m_nStatus == 500 && fnErrorCode(resStuck) == "internal_error",
                  "无法形成可推进游标：返回明确读取错误，不返回重复游标（实际 " +
                      std::to_string(resStuck.m_nStatus) + " " + fnErrorCode(resStuck) + "）");
        }
    }
    // ⑮ 非法/绑定错误的游标仍被拒绝（保留原有游标编码与查询绑定校验）。
    const std::string strPkgCursor = "pkg-revpage-cursor";
    seedAnnotationReviewsForTest(pMeta, strProject, strPkgCursor, u64Episode, {1, 2}, {});
    const auto fnStatusForCursor = [&](const std::string &strCursor) {
        return engine.annotationListReviews(strProject, strPkgCursor, u64Episode, 1, strCursor)
            .m_nStatus;
    };
    check(fnStatusForCursor("%%%") == 400, "非法游标（非 base64url）：400 invalid_request");
    check(fnStatusForCursor(sp::base64UrlEncode(strPkgCursor + "|0")) == 400,
          "非法游标（缺少序号分隔）：400 invalid_request");
    check(fnStatusForCursor(sp::base64UrlEncode("other-package|0:1")) == 400,
          "绑定错误的游标（包不匹配）：400 invalid_request");
    check(fnStatusForCursor(sp::base64UrlEncode(strPkgCursor + "|1:1")) == 400,
          "绑定错误的游标（episode 不匹配）：400 invalid_request");
    check(fnStatusForCursor(sp::base64UrlEncode(strPkgCursor + "|0:abc")) == 400,
          "非法游标（序号非数字）：400 invalid_request");
    {
        const EngineResult resValid =
            engine.annotationListReviews(strProject, strPkgCursor, u64Episode, 1, "");
        const bool bCursorUsable =
            resValid.m_nStatus == 200 && resValid.m_jsBody["next_cursor"].is_string() &&
            engine
                    .annotationListReviews(strProject, strPkgCursor, u64Episode, 1,
                                           resValid.m_jsBody["next_cursor"].get<std::string>())
                    .m_nStatus == 200;
        check(bCursorUsable, "合法游标仍可继续翻页（绑定校验不误伤）");
    }
    engine.stop();
}

// AI 候选写入草稿（cv30）：服务端解析权威成功结果、确定性 event_id、草稿级 ai_sources、
// 幂等回放、过期/伪造/跨项目拒绝、整批原子与重启后恢复。
//
// 判别性：去掉 apply 内的 getAiWindowResult/冻结上下文复核，或让普通 PUT 覆盖含来源的草稿，
// 本用例会在“伪造/陈旧被拒”“来源仍存在”处失败。
void testAnnotationAiImportProvenance(const fs::path &pathRoot) {
    using namespace sp::engine;
    using sp::Json;
    const std::string strProject = "proj-ai-import";
    const std::string strOtherProject = "proj-ai-other";
    const std::string strPackageId(32, 'a');
    const std::string strOtherPackageId(32, 'd');
    const std::string strUser = "user-ai-import";
    const std::string strLeaseToken = "lease-ai-import";
    const std::string strLeaseDigest = sp::tokenDigest(strLeaseToken);
    const std::string strTaskId(32, '1');
    const std::string strOtherTaskId(32, '9');
    const std::string strLabelId(32, 'c');
    const std::string strSid1(32, '2');
    const std::string strSid2(32, '3');
    const std::string strSid3(32, '4');
    const std::string strSidEdge(32, '5');
    const std::string strSidNoLabel(32, 'a');
    const std::string strSidNeither(32, 'b');
    const uint64_t u64StartUs = 0;
    const uint64_t u64EndUs = 9000000;
    const uint64_t u64LabelRevision = 7;
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const std::string strManifestDigest(64, 'b');
    const std::string strInputDigest(64, 'e');
    const std::string strRequestDigest(64, 'f');
    const std::string strEvidenceDigest(64, '0');
    const std::string strCallKey(32, '6');
    const std::string strWorker = "ai-worker";
    const std::string strSessionDigest(64, 'a');

    fs::remove_all(pathRoot / "annot-ai-import");
    sp::Config config = makeEngineConfig(pathRoot / "annot-ai-import");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "AI 导入：引擎启动");
    waitEngineLeader(engine, "AI 导入");
    MetaState *pMeta = metaStateForTest(engine);

    // 显式 per-project 夹具激活（没有用户可调用的 HTTP 激活入口），并准备可信会话、用户
    // 与 annotation.edit 授权；apply 现在无条件复核权限与租约持有者。
    check(engine.enableAiAdmissionForTest(strProject), "AI 导入：per-project admission 夹具");
    WebUserRecord webUser;
    webUser.m_strUserId = strUser;
    webUser.m_strUsername = "ai-import-user";
    webUser.m_strUsernameNormalized = "ai-import-user";
    webUser.m_strDisplayName = "AI Import User";
    webUser.m_bDisabled = false;
    webUser.i64CreatedAtMs = i64NowMs - 1000;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyUser(strUser), encodeWebUser(webUser)),
          "AI 导入：用户记录写入");
    WebUserProjectRecord grant;
    grant.m_strUserId = strUser;
    grant.m_strProjectId = strProject;
    grant.m_bCanWrite = true;
    grant.m_jsPermissions = sp::Json::array({"data.read", "annotation.edit"});
    check(pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strUser, strProject),
                            encodeUserProject(grant)),
          "AI 导入：annotation.edit 授权写入");
    WebSessionRecord session;
    session.m_strDigest = strSessionDigest;
    session.m_strUserId = strUser;
    session.m_strProjectId = strProject;
    session.m_strKind = "program";
    session.m_strScope = "metadata,transfer";
    session.i64CreatedAtMs = i64NowMs - 1000;
    session.i64LastSeenAtMs = i64NowMs - 1000;
    session.i64AbsoluteExpiresMs = i64NowMs + 3600000;
    session.m_bRevoked = false;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyWebSession(strSessionDigest),
                            encodeWebSession(session)),
          "AI 导入：可信会话写入");

    // 源包版本 1（PUBLISHED，摘要与任务冻结源一致）。
    sp::Json jsEntries = sp::Json::array();
    jsEntries.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-raw-ai"}});
    const std::string strRawDigest = sp::rawMappingDigest(jsEntries);
    const std::string strPackageJson =
        sp::dumpJson({{"package_id", strPackageId},
                      {"project_id", strProject},
                      {"next_version", 2},
                      {"latest_version", 1},
                      {"created_at", "2026-11-30T00:00:00Z"}});
    const std::string strVersionJson = sp::dumpJson(
        {{"package_id", strPackageId},
         {"version", 1},
         {"state", "PUBLISHED"},
         {"created_at", "2026-11-30T00:00:00Z"},
         {"published_at", "2026-11-30T00:00:00Z"},
         {"manifest_digest", strManifestDigest},
         {"manifest", {{"metadata", sp::Json::object()}, {"entries", jsEntries}}}});
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackageId, strPackageJson)),
              "ai import pkg")
              .value("ok", false),
          "AI 导入：包记录写入");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodePutPackageVersion(strPackageId, 1,
                                                               strVersionJson)),
              "ai import ver")
              .value("ok", true),
          "AI 导入：版本 1 发布");

    // 标签集 revision=7，含一个启用标签。
    AnnotationLabel label;
    label.m_strLabelId = strLabelId;
    label.m_strName = "reach";
    label.m_strColor = "#112233";
    label.m_bActive = true;
    AnnotationLabelSetRecord labels;
    labels.m_strProjectId = strProject;
    labels.m_u64Revision = u64LabelRevision;
    labels.m_vLabels.push_back(label);
    check(pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProject),
                            encodeAnnotationLabels(labels)),
          "AI 导入：标签集写入");

    // 工作区 READY（annotationAiImport 只要求存在/可读）。
    AnnotationWorkspaceRecord workspace;
    workspace.m_strProjectId = strProject;
    workspace.m_strPackageId = strPackageId;
    workspace.m_u64SourceVersion = 1;
    workspace.m_strRawDigest = strRawDigest;
    workspace.m_strPrepState = "READY";
    workspace.i64UpdatedAtMs = i64NowMs;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationWorkspace(strProject, strPackageId),
                            encodeAnnotationWorkspace(workspace)),
          "AI 导入：工作区 READY");

    // 当前标注用途租约，草稿 revision=0。
    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 1;
    episode.m_u64DraftRevision = 0;
    episode.m_strDraftJson = "[]";
    episode.m_strLeaseUserId = strUser;
    episode.m_strLeasePurpose = "annotation";
    episode.m_strLeaseTokenDigest = strLeaseDigest;
    episode.i64LeaseExpiresMs = i64NowMs + 3600000;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0),
                            encodeAnnotationEpisode(episode)),
          "AI 导入：租约与空草稿写入");

    // 权威 AI 任务/窗口/成功结果。
    ai::MetaStateAiTaskStoreIo io(*pMeta);
    Json jsConfig = {{"schema", "sp_ai_openai_config_v1"}, {"revision", 1},
                     {"protocol", "openai_response"}};
    check(pMeta->putGeneric(MetaState::cfMeta(), ai::kOpenAiConfigCurrentKey,
                            sp::dumpJson(jsConfig)),
          "AI 导入：冻结配置写入");
    ai::AiTaskCreateCommand create;
    create.m_strProjectId = strProject;
    create.m_strTaskId = strTaskId;
    create.m_strWindowId = ai::aiWindowId(strTaskId, "0", u64StartUs, u64EndUs);
    create.m_strCreatedBy = "creator-ai";
    create.m_i64CreatedAtMs = i64NowMs - 1000;
    create.m_eKind = ai::AiTaskKind::kAnnotationCandidate;
    create.m_source = ai::AiSourceRef{strPackageId, 1, strManifestDigest};
    create.m_strInputManifestDigest = strInputDigest;
    create.m_strPreviewPackageId = "pkg-preview-ai";
    create.m_u64PreviewVersion = 1;
    create.m_strPreviewManifestDigest = strManifestDigest;
    create.m_strEpisodeId = "0";
    create.m_u64EpisodeDurationUs = 10000000;
    create.m_u64StartUs = u64StartUs;
    create.m_u64EndUs = u64EndUs;
    create.m_target.m_eKind = ai::AiTaskKind::kAnnotationCandidate;
    create.m_target.m_annotation.m_u64LabelRevision = u64LabelRevision;
    create.m_strModelProfileId = "profile-ai";
    create.m_u64ModelProfileRevision = 1;
    create.m_strPromptId = "prompt-ai";
    create.m_u64PromptRevision = 1;
    create.m_strServiceConfigDigest = sp::jsonDigest(jsConfig);
    create.m_strRequestParametersDigest = strRequestDigest;
    create.m_strConsentDigest = strEvidenceDigest;
    check(ai::createAiTask(io, create).m_eStatus == ai::AiStoreStatus::kApplied,
          "AI 导入：任务创建");
    ai::AiTaskClaimCommand claim;
    claim.m_strProjectId = strProject;
    claim.m_strTaskId = strTaskId;
    claim.m_strOwnerUserId = strWorker;
    claim.m_u64ExpectedAttempt = 0;
    claim.m_strLeaseDigest = strLeaseDigest;
    claim.m_i64LeaseExpiresMs = i64NowMs + 600000;
    claim.m_i64NowMs = i64NowMs;
    check(ai::claimAiTask(io, claim).m_eStatus == ai::AiStoreStatus::kApplied,
          "AI 导入：任务领取");
    ai::AiWindowCallCommand call;
    call.m_strProjectId = strProject;
    call.m_strTaskId = strTaskId;
    call.m_strWindowId = create.m_strWindowId;
    call.m_strOwnerUserId = strWorker;
    call.m_u64Attempt = 1;
    call.m_strLeaseDigest = strLeaseDigest;
    call.m_strCallKey = strCallKey;
    call.m_strRequestDigest = strRequestDigest;
    call.m_strEvidenceManifestDigest = strEvidenceDigest;
    call.m_strEvidenceManifestJson = "{}";
    call.m_i64NowMs = i64NowMs;
    const ai::AiWindowCallResult called = ai::beginAiWindowCall(io, call);
    check(called.m_eStatus == ai::AiStoreStatus::kApplied && called.m_bAuthorized,
          "AI 导入：begin-call 授权");

    const auto fnItem = [&](const std::string &strSid, const std::string &strKind,
                            uint64_t u64Start, uint64_t u64End, bool bEdge,
                            const Json &jsAttrs) {
        return Json{{"suggestion_id", strSid},
                    {"kind", strKind},
                    {"label_id", strLabelId},
                    {"start_us", u64Start},
                    {"end_us", u64End},
                    {"edge_truncated", bEdge},
                    {"attrs", jsAttrs},
                    {"rationale", "model prose must not be persisted"},
                    {"evidence_refs", Json::array()}};
    };
    Json jsProjection = Json::array();
    jsProjection.push_back(fnItem(strSid1, "interval", 1000000, 2000000, false,
                                  Json{{"arm", "left"}, {"object_id", nullptr}}));
    jsProjection.push_back(fnItem(strSid2, "point", 3000000, 3000000, false,
                                  Json{{"arm", nullptr}, {"object_id", "obj-1"}}));
    jsProjection.push_back(fnItem(strSid3, "interval", 4000000, 5000000, false,
                                  Json{{"arm", nullptr}, {"object_id", nullptr}}));
    jsProjection.push_back(fnItem(strSidEdge, "interval", 0, 1000000, true, Json::object()));
    // 未提升 clip 标签：候选缺省 label_id，note 承载标签文本；另一条两者都没有应被拒绝。
    Json jsNoLabelItem = fnItem(strSidNoLabel, "point", 6000000, 6000000, false, Json::object());
    jsNoLabelItem.erase("label_id");
    jsNoLabelItem["note"] = "未提升标签";
    jsProjection.push_back(jsNoLabelItem);
    Json jsNeitherItem = fnItem(strSidNeither, "point", 7000000, 7000000, false, Json::object());
    jsNeitherItem.erase("label_id");
    jsProjection.push_back(jsNeitherItem);
    // 第二条候选带自由文本 note（含换行）：导入必须原样写入事件，且来源/导入摘要覆盖这段文本。
    const std::string strAiNote = "AI 生成备注：\n夹取阶段";
    jsProjection[1]["note"] = strAiNote;
    Json jsResult = {{"schema", "sp_ai_result_v1"}, {"items", Json::array()}};
    ai::AiWindowResultCommand result;
    result.m_strProjectId = strProject;
    result.m_strTaskId = strTaskId;
    result.m_strWindowId = create.m_strWindowId;
    result.m_strOwnerUserId = strWorker;
    result.m_u64Attempt = 1;
    result.m_strLeaseDigest = strLeaseDigest;
    result.m_strCallKey = strCallKey;
    result.m_i64NowMs = i64NowMs;
    result.m_eOutcome = ai::AiWindowOutcome::kSucceeded;
    result.m_strRequestDigest = strRequestDigest;
    result.m_strEvidenceManifestDigest = strEvidenceDigest;
    result.m_strResultJson = sp::canonicalJson(jsResult);
    result.m_strResultDigest = sp::jsonDigest(jsResult);
    result.m_strProjectionJson = sp::canonicalJson(jsProjection);
    const ai::AiWindowSuccessResult recorded =
        ai::recordAiWindowSuccessAndFinalize(io, result);
    check(recorded.m_eStatus == ai::AiStoreStatus::kApplied ||
              recorded.m_eStatus == ai::AiStoreStatus::kReplayed,
          "AI 导入：成功结果落盘");

    // 无租约/伪造令牌：apply 在写入前拒绝。
    EngineResult resNoLease = engine.annotationAiImport(
        strProject, strPackageId, 0, "forged-lease", 0, strTaskId, {strSid1},
        "ai-import-nolease", strUser, Json{{"session_digest", strSessionDigest}});
    check(resNoLease.m_nStatus == 409 &&
              resNoLease.m_jsBody["error"].value("code", std::string()) == "lease_conflict",
          "AI 导入：伪造/无租约 -> 409 lease_conflict（实际 " +
              std::to_string(resNoLease.m_nStatus) + " " +
              sp::dumpJson(resNoLease.m_jsBody) + "）");
    // 操作者与租约持有者不符（即使持有另一份有效会话）也必须拒绝。
    EngineResult resWrongActor = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 0, strTaskId, {strSid1},
        "ai-import-wrong-actor", "user-other", Json{{"session_digest", strSessionDigest}});
    check(resWrongActor.m_nStatus == 409 &&
              resWrongActor.m_jsBody["error"].value("code", std::string()) == "lease_conflict",
          "AI 导入：操作者非租约持有者 -> 409 lease_conflict");

    // 标签停用后导入必须 ai_stale，且不推进草稿；恢复后继续正常流程。
    AnnotationLabelSetRecord inactiveLabels = labels;
    inactiveLabels.m_vLabels[0].m_bActive = false;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProject),
                            encodeAnnotationLabels(inactiveLabels)),
          "AI 导入：标签停用写入");
    EngineResult resStaleLabel = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 0, strTaskId, {strSid1},
        "ai-import-inactive-label", strUser, Json{{"session_digest", strSessionDigest}});
    check(resStaleLabel.m_nStatus == 409 &&
              resStaleLabel.m_jsBody["error"].value("code", std::string()) == "ai_stale",
          "AI 导入：停用标签 -> 409 ai_stale（实际 " +
              std::to_string(resStaleLabel.m_nStatus) + " " +
              sp::dumpJson(resStaleLabel.m_jsBody) + "）");
    const auto optEpisodeAfterStaleRaw =
        pMeta->getGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
    const auto optEpisodeAfterStale =
        optEpisodeAfterStaleRaw.has_value()
            ? decodeAnnotationEpisode(*optEpisodeAfterStaleRaw)
            : std::optional<AnnotationEpisodeRecord>();
    check(optEpisodeAfterStale.has_value() &&
              optEpisodeAfterStale->m_u64DraftRevision == 0 &&
              optEpisodeAfterStale->m_strDraftJson == "[]",
          "AI 导入：停用标签拒绝不写草稿");
    check(pMeta->putGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProject),
                            encodeAnnotationLabels(labels)),
          "AI 导入：标签恢复启用");

    // 缺省 label_id + 非空 note：note 成为 clip 标签，事件不带 label_id；后续 AI 草稿
    // 保存仍能对账（来源与事件都不含 label_id）。
    EngineResult resNoLabelImport = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 0, strTaskId, {strSidNoLabel},
        "ai-import-nolabel", strUser, Json{{"session_digest", strSessionDigest}});
    const Json jsNoLabelEvents =
        resNoLabelImport.m_jsBody.value("events", Json::array());
    check(resNoLabelImport.m_nStatus == 200 && jsNoLabelEvents.size() == 1 &&
              !jsNoLabelEvents[0].contains("label_id") &&
              jsNoLabelEvents[0].value("note", std::string()) == "未提升标签",
          "AI 导入：缺省 label_id 的候选以 note 作为 clip 标签（实际 " +
              std::to_string(resNoLabelImport.m_nStatus) + " " +
              sp::dumpJson(resNoLabelImport.m_jsBody) + "）");
    EngineResult resNoLabelSave = engine.annotationSaveDraftAi(
        strProject, strPackageId, 0, strLeaseToken, 1, jsNoLabelEvents, Json::object(),
        Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
    check(resNoLabelSave.m_nStatus == 200 &&
              resNoLabelSave.m_jsBody.value("draft_revision", uint64_t{0}) == 2,
          "AI 保存：缺省 label_id 的 AI 事件对账成功（实际 " +
              std::to_string(resNoLabelSave.m_nStatus) + " " +
              sp::dumpJson(resNoLabelSave.m_jsBody) + "）");
    // 既无 label_id 又无 note：整批拒绝，不写草稿。
    EngineResult resNeither = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 2, strTaskId, {strSidNeither},
        "ai-import-neither", strUser, Json{{"session_digest", strSessionDigest}});
    check(resNeither.m_nStatus == 422 &&
              resNeither.m_jsBody["error"].value("code", std::string()) ==
                  "ai_invalid_result",
          "AI 导入：既无标签又无 note 的候选被拒绝（实际 " +
              std::to_string(resNeither.m_nStatus) + " " +
              sp::dumpJson(resNeither.m_jsBody) + "）");
    // 恢复种子草稿，继续既有用例的修订号编号。
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationEpisode(strProject, strPackageId, 0),
                            encodeAnnotationEpisode(episode)),
          "AI 导入：恢复种子草稿");

    // 正常导入两条候选。
    EngineResult resImport = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 0, strTaskId, {strSid1, strSid2},
        "ai-import-1", strUser, Json{{"session_digest", strSessionDigest}});
    check(resImport.m_nStatus == 200 &&
              resImport.m_jsBody.value("draft_revision", uint64_t{0}) == 1 &&
              resImport.m_jsBody.value("events", Json::array()).size() == 2 &&
              resImport.m_jsBody.value("ai_sources", Json::array()).size() == 2 &&
              resImport.m_jsBody.value("imported_ids", Json::array()).size() == 2,
          "AI 导入：两条候选写入草稿（实际 " + std::to_string(resImport.m_nStatus) + " " +
              sp::dumpJson(resImport.m_jsBody) + "）");
    const Json jsImported = resImport.m_jsBody.value("events", Json::array());
    const Json jsSourcesImported = resImport.m_jsBody.value("ai_sources", Json::array());
    check(jsImported.size() == 2 &&
              jsImported[0].value("kind", std::string()) == "interval" &&
              jsImported[1].value("kind", std::string()) == "point" &&
              jsImported[0].value("attrs", Json::object()).value("arm", std::string()) == "left" &&
              !jsImported[1].value("attrs", Json::object()).contains("arm") &&
              jsImported[1].value("attrs", Json::object()).value("object_id", std::string()) ==
                  "obj-1" &&
              jsImported[0].value("note", std::string("x")) == "reach" &&
              jsImported[0].value("event_id", std::string()).size() == 32,
          "AI 导入：事件归一化（null attrs 省略、缺 note 从标签名补齐、确定性 ID）");
    check(jsSourcesImported[0].value("task_id", std::string()) == strTaskId &&
              jsSourcesImported[0].value("window_id", std::string()) == create.m_strWindowId &&
              jsSourcesImported[0].value("result_digest", std::string()) == result.m_strResultDigest &&
              jsSourcesImported[0].value("source_event_digest", std::string()).size() == 64 &&
              jsSourcesImported[0].value("imported_event_digest", std::string()).size() == 64 &&
              jsSourcesImported[0].value("baseline_target", Json::object())
                      .value("label_revision", uint64_t{0}) == u64LabelRevision &&
              sp::dumpJson(jsSourcesImported).find("model prose") == std::string::npos,
          "AI 导入：来源为紧凑证据快照且不含模型正文");
    // note 进入事件正文；有 label_id 但缺 note 的候选从项目标签名补齐。
    check(jsImported[1].value("note", std::string()) == strAiNote,
          "AI 导入：候选 note 写入事件");
    const Json &jsSourceWithNote = jsSourcesImported[1];
    const Json jsSourceEventWithNote =
        jsSourceWithNote.value("source_event", Json::object());
    check(jsSourceEventWithNote.value("note", std::string()) == strAiNote &&
              jsSourceWithNote.value("source_event_digest", std::string()) ==
                  sp::jsonDigest(jsSourceEventWithNote) &&
              jsSourceWithNote.value("imported_event_digest", std::string()) ==
                  sp::jsonDigest(jsImported[1]),
          "AI 导入：note 进入来源快照并覆盖导入摘要");
    Json jsSourceEventNoNote = jsSourceEventWithNote;
    jsSourceEventNoNote["note"] = "";
    check(sp::jsonDigest(jsSourceEventNoNote) !=
              jsSourceWithNote.value("source_event_digest", std::string()),
          "AI 导入：来源摘要确实覆盖 note 文本");
    const Json jsSourceNoNote = jsSourcesImported[0].value("source_event", Json::object());
    check(jsSourceNoNote.value("note", std::string("x")) == "reach" &&
              jsSourcesImported[0].value("source_event_digest", std::string()) ==
                  sp::jsonDigest(jsSourceNoNote) &&
              jsImported[0].value("note", std::string("x")) == "reach",
          "AI 导入：缺 note 的候选从标签名补齐 note");

    // 同一 Idempotency-Key 同正文重放：同一结果、不重复写事件。
    EngineResult resReplay = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 0, strTaskId, {strSid1, strSid2},
        "ai-import-1", strUser, Json{{"session_digest", strSessionDigest}});
    check(resReplay.m_nStatus == 200 &&
              resReplay.m_jsBody.value("draft_revision", uint64_t{0}) == 1 &&
              resReplay.m_jsBody.value("events", Json::array()).size() == 2 &&
              resReplay.m_jsBody.value("ai_sources", Json::array()).size() == 2,
          "AI 导入：同键重放返回原结果（实际 " + std::to_string(resReplay.m_nStatus) + " " +
              sp::dumpJson(resReplay.m_jsBody) + "）");
    // 同键异正文：409 idempotency_conflict。
    EngineResult resKeyConflict = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 0, strTaskId, {strSid1},
        "ai-import-1", strUser, Json{{"session_digest", strSessionDigest}});
    check(resKeyConflict.m_nStatus == 409 &&
              resKeyConflict.m_jsBody["error"].value("code", std::string()) ==
                  "idempotency_conflict",
          "AI 导入：同键异正文 -> 409 idempotency_conflict");

    // 整批原子：第一条新候选合法、第二条截断候选非法 -> 整批拒绝，草稿不推进。
    EngineResult resAtomic = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 1, strTaskId, {strSid3, strSidEdge},
        "ai-import-atomic", strUser, Json{{"session_digest", strSessionDigest}});
    check(resAtomic.m_nStatus == 422 &&
              resAtomic.m_jsBody["error"].value("code", std::string()) ==
                  "ai_edge_confirmation_required",
          "AI 导入：截断候选整批拒绝（实际 " + std::to_string(resAtomic.m_nStatus) + " " +
              sp::dumpJson(resAtomic.m_jsBody) + "）");
    const auto optEpisodeAfterAtomicRaw =
        pMeta->getGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
    const auto optEpisodeAfterAtomic =
        optEpisodeAfterAtomicRaw.has_value()
            ? decodeAnnotationEpisode(*optEpisodeAfterAtomicRaw)
            : std::optional<AnnotationEpisodeRecord>();
    check(optEpisodeAfterAtomic.has_value() &&
              optEpisodeAfterAtomic->m_u64DraftRevision == 1 &&
              sp::parseJsonStrict(optEpisodeAfterAtomic->m_strDraftJson, "draft").size() == 2 &&
              sp::parseJsonStrict(optEpisodeAfterAtomic->m_strAiSourcesJson, "sources").size() == 2,
          "AI 导入：失败批不产生部分事件/来源，修订号不变");
    // 伪造的 suggestion_id（形状合法但不在权威投影）必须整批拒绝，且不写草稿。
    EngineResult resForged = engine.annotationAiImport(
        strProject, strPackageId, 0, strLeaseToken, 1, strTaskId, {std::string(32, '7')},
        "ai-import-forged", strUser, Json{{"session_digest", strSessionDigest}});
    check(resForged.m_nStatus == 422 &&
              resForged.m_jsBody["error"].value("code", std::string()) ==
                  "ai_suggestion_not_found",
          "AI 导入：伪造候选 ID -> 422 ai_suggestion_not_found");
    const auto optEpisodeAfterForgedRaw =
        pMeta->getGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
    const auto optEpisodeAfterForged =
        optEpisodeAfterForgedRaw.has_value()
            ? decodeAnnotationEpisode(*optEpisodeAfterForgedRaw)
            : std::optional<AnnotationEpisodeRecord>();
    check(optEpisodeAfterForged.has_value() &&
              optEpisodeAfterForged->m_u64DraftRevision == 1 &&
              sp::parseJsonStrict(optEpisodeAfterForged->m_strDraftJson, "draft").size() == 2,
          "AI 导入：伪造候选不推进修订号");
    check(engine.annotationSaveDraft(strProject, strPackageId, 0, strLeaseToken, 1,
                                     Json::array(), Json::object())
                  .m_nStatus == 409,
          "AI 导入：含来源的草稿拒绝普通 draft PUT（不改动/不清空来源）");

    // cv31 来源感知保存：只读服务端来源，客户端不能自带 ai_sources。
    const std::string strEvent0 = jsImported[0].value("event_id", std::string());
    const std::string strEvent1 = jsImported[1].value("event_id", std::string());
    Json jsLatestEvents = jsImported;
    EngineResult resSave0 = engine.annotationSaveDraftAi(
        strProject, strPackageId, 0, strLeaseToken, 1, jsLatestEvents, Json::object(),
        Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
    check(resSave0.m_nStatus == 200 &&
              resSave0.m_jsBody.value("draft_revision", uint64_t{0}) == 2 &&
              resSave0.m_jsBody.value("ai_sources", Json::array()).size() == 2 &&
              resSave0.m_jsBody.value("review_required_event_ids", Json::array()).empty(),
          "AI 保存：无改动保存成功且返回来源（实际 " + std::to_string(resSave0.m_nStatus) + " " +
              sp::dumpJson(resSave0.m_jsBody) + "）");
    // 修改有来源事件并提供当前内容修订理由 -> ATTACHED，理由持久化，无 review_required。
    Json jsEdited = jsImported;
    jsEdited[0]["note"] = "人工调整";
    Json jsReasons = Json::object();
    jsReasons[strEvent0] = "调整了动作边界";
    EngineResult resSaveEdit = engine.annotationSaveDraftAi(
        strProject, strPackageId, 0, strLeaseToken, 2, jsEdited, Json::object(), jsReasons,
        strUser, Json{{"session_digest", strSessionDigest}});
    const Json jsEditedSources = resSaveEdit.m_jsBody.value("ai_sources", Json::array());
    check(resSaveEdit.m_nStatus == 200 &&
              resSaveEdit.m_jsBody.value("draft_revision", uint64_t{0}) == 3 &&
              jsEditedSources.size() == 2 &&
              jsEditedSources[0].value("state", std::string()) == "ATTACHED" &&
              jsEditedSources[0].value("reason", std::string()) == "调整了动作边界" &&
              !jsEditedSources[0].value("review_required", true),
          "AI 保存：有理由的调整保留 ATTACHED 与理由");
    jsLatestEvents = jsEdited;
    // 再次修改但未给理由：允许保存草稿，但标记 review_required（提交必须失败）。
    Json jsNoReason = jsEdited;
    jsNoReason[0]["note"] = "再次调整";
    EngineResult resSaveNoReason = engine.annotationSaveDraftAi(
        strProject, strPackageId, 0, strLeaseToken, 3, jsNoReason, Json::object(),
        Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
    check(resSaveNoReason.m_nStatus == 200 &&
              resSaveNoReason.m_jsBody.value("draft_revision", uint64_t{0}) == 4 &&
              resSaveNoReason.m_jsBody.value("review_required_event_ids", Json::array()).size() == 1,
          "AI 保存：无理由调整标 review_required 但不阻断保存");
    // 非法理由（指向不存在事件）整批拒绝，旧草稿/修订/租约保持。
    Json jsBadReasons = Json::object();
    jsBadReasons[std::string(32, '8')] = "错位理由";
    EngineResult resBadReason = engine.annotationSaveDraftAi(
        strProject, strPackageId, 0, strLeaseToken, 4, jsNoReason, Json::object(), jsBadReasons,
        strUser, Json{{"session_digest", strSessionDigest}});
    check(resBadReason.m_nStatus == 422 &&
              resBadReason.m_jsBody["error"].value("code", std::string()) ==
                  "ai_provenance_reason_unknown_event",
          "AI 保存：非法理由 -> 422 且不写草稿（实际 " +
              std::to_string(resBadReason.m_nStatus) + " " +
              sp::dumpJson(resBadReason.m_jsBody) + "）");
    const auto optAfterBadReasonRaw =
        pMeta->getGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
    const auto optAfterBadReason =
        optAfterBadReasonRaw.has_value()
            ? decodeAnnotationEpisode(*optAfterBadReasonRaw)
            : std::optional<AnnotationEpisodeRecord>();
    check(optAfterBadReason.has_value() && optAfterBadReason->m_u64DraftRevision == 4 &&
              optAfterBadReason->m_strLeaseTokenDigest == strLeaseDigest,
          "AI 保存：非法理由不推进修订号、不丢租约");
    // 提升片段标签会让项目标签 revision 前进：只有当**每个**漂移来源都有自己的非空编辑理由、
    // 且该来源事件引用的标签仍然启用时，才把该来源冻结的标签 revision 重新对齐到当前值。
    // 本块在结束时恢复标签集与 episode 记录，不影响后续流程。
    {
        const auto optLabelsRaw =
            pMeta->getGeneric(MetaState::cfMeta(), keyAnnotationLabels(strProject));
        const auto optLabels = optLabelsRaw.has_value()
            ? decodeAnnotationLabels(*optLabelsRaw)
            : std::optional<AnnotationLabelSetRecord>();
        check(optLabels.has_value() && optAfterBadReason.has_value(),
              "标签集与草稿记录可读（用于模拟提升片段标签）");
        if (optLabels.has_value() && optAfterBadReason.has_value()) {
            const AnnotationLabelSetRecord labelsBefore = *optLabels;
            const std::string strNewLabelId = std::string(32, 'a');
            AnnotationLabelSetRecord promoted = labelsBefore;
            promoted.m_u64Revision += 1;
            AnnotationLabel newLabel;
            newLabel.m_strLabelId = strNewLabelId;
            newLabel.m_strName = "提升后的标签";
            newLabel.m_strColor = "#445566";
            newLabel.m_bActive = true;
            promoted.m_vLabels.push_back(newLabel);
            const auto fnPutLabels = [&](const AnnotationLabelSetRecord &jsSet) {
                return pMeta->putGeneric(MetaState::cfMeta(),
                                         keyAnnotationLabels(strProject),
                                         encodeAnnotationLabels(jsSet));
            };
            check(fnPutLabels(promoted),
                  "标签集新增启用标签并前进 revision（模拟提升片段标签）");

            // 1) 完全没有理由：拒绝。
            EngineResult resDrift = engine.annotationSaveDraftAi(
                strProject, strPackageId, 0, strLeaseToken, 4, jsNoReason, Json::object(),
                Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
            check(resDrift.m_nStatus == 409 &&
                      resDrift.m_jsBody["error"].value("code", std::string()) == "ai_stale",
                  "标签 revision 漂移且无理由仍拒绝（实际 " +
                      std::to_string(resDrift.m_nStatus) + " " +
                      sp::dumpJson(resDrift.m_jsBody) + "）");

            // 2) 只有部分漂移来源带理由：仍拒绝。
            Json jsOneReason = Json::object();
            jsOneReason[strEvent0] = "提升片段标签为项目标签";
            EngineResult resPartial = engine.annotationSaveDraftAi(
                strProject, strPackageId, 0, strLeaseToken, 4, jsNoReason, Json::object(),
                jsOneReason, strUser, Json{{"session_digest", strSessionDigest}});
            check(resPartial.m_nStatus == 409 &&
                      resPartial.m_jsBody["error"].value("code", std::string()) == "ai_stale",
                  "只有部分漂移来源带理由仍拒绝（实际 " +
                      std::to_string(resPartial.m_nStatus) + " " +
                      sp::dumpJson(resPartial.m_jsBody) + "）");

            // 3) 非提升类变更：让某个来源事件引用的标签停用，即使带理由也拒绝。
            Json jsAllReasons = Json::object();
            jsAllReasons[strEvent0] = "提升片段标签为项目标签";
            jsAllReasons[strEvent1] = "标签集因提升片段标签而变更，本事件未改动";
            AnnotationLabelSetRecord deactivated = labelsBefore;
            deactivated.m_u64Revision += 2;
            const std::string strEvent1Label =
                jsNoReason[1].value("label_id", std::string());
            for (AnnotationLabel &jsDeactivatedLabel : deactivated.m_vLabels) {
                if (jsDeactivatedLabel.m_strLabelId == strEvent1Label) {
                    jsDeactivatedLabel.m_bActive = false;
                }
            }
            check(fnPutLabels(deactivated),
                  "标签集停用来源事件引用的标签并前进 revision（非提升类变更）");
            EngineResult resDeactivated = engine.annotationSaveDraftAi(
                strProject, strPackageId, 0, strLeaseToken, 4, jsNoReason, Json::object(),
                jsAllReasons, strUser, Json{{"session_digest", strSessionDigest}});
            check(resDeactivated.m_nStatus == 409 &&
                      resDeactivated.m_jsBody["error"].value("code", std::string()) ==
                          "ai_stale",
                  "来源自身标签已停用时即使带理由也拒绝（实际 " +
                      std::to_string(resDeactivated.m_nStatus) + " " +
                      sp::dumpJson(resDeactivated.m_jsBody) + "）");

            // 4) 每个漂移来源都有理由、且改绑到新启用的标签：成功并全部重新对齐。
            check(fnPutLabels(promoted), "恢复为提升后的标签集");
            Json jsPromoted = jsNoReason;
            jsPromoted[0]["label_id"] = strNewLabelId;
            EngineResult resPromote = engine.annotationSaveDraftAi(
                strProject, strPackageId, 0, strLeaseToken, 4, jsPromoted, Json::object(),
                jsAllReasons, strUser, Json{{"session_digest", strSessionDigest}});
            const Json jsPromoteSources =
                resPromote.m_jsBody.value("ai_sources", Json::array());
            bool bAligned = !jsPromoteSources.empty();
            for (const Json &jsSource : jsPromoteSources) {
                if (jsSource.value("baseline_target", Json::object())
                        .value("label_revision", uint64_t{0}) != promoted.m_u64Revision) {
                    bAligned = false;
                }
            }
            check(resPromote.m_nStatus == 200 && bAligned,
                  "逐来源理由且标签仍启用时重新对齐全部漂移来源（实际 " +
                      std::to_string(resPromote.m_nStatus) + " " +
                      sp::dumpJson(resPromote.m_jsBody) + "）");

            // 恢复共享流程状态：标签集与 episode 记录回到本块之前。
            check(fnPutLabels(labelsBefore), "恢复标签集");
            check(pMeta->putGeneric(MetaState::cfMeta(),
                                    keyAnnotationEpisode(strProject, strPackageId, 0),
                                    encodeAnnotationEpisode(*optAfterBadReason)),
                  "恢复草稿记录");
        }
    }
    // 删除有来源事件 -> REMOVED；同一 event_id 撤销恢复 -> ATTACHED。
    Json jsDeleted = Json::array();
    jsDeleted.push_back(jsImported[0]);
    EngineResult resDelete = engine.annotationSaveDraftAi(
        strProject, strPackageId, 0, strLeaseToken, 4, jsDeleted, Json::object(),
        Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
    check(resDelete.m_nStatus == 200 &&
              resDelete.m_jsBody.value("ai_sources", Json::array())[1].value(
                  "state", std::string()) == "REMOVED",
          "AI 保存：删除来源事件标 REMOVED 并保留来源记录");
    EngineResult resUndo = engine.annotationSaveDraftAi(
        strProject, strPackageId, 0, strLeaseToken,
        resDelete.m_jsBody.value("draft_revision", uint64_t{0}), jsImported, Json::object(),
        Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
    check(resUndo.m_nStatus == 200 &&
              resUndo.m_jsBody.value("ai_sources", Json::array())[1].value(
                  "state", std::string()) == "ATTACHED",
          "AI 保存：同一 event_id 撤销恢复 ATTACHED");
    jsLatestEvents = jsImported;

    // 跨项目：另一个项目即使有工作区/租约与权限，也不能用本项目的任务 ID 导入。
    check(engine.enableAiAdmissionForTest(strOtherProject),
          "AI 导入：另一项目 admission 夹具");
    WebUserProjectRecord otherGrant;
    otherGrant.m_strUserId = strUser;
    otherGrant.m_strProjectId = strOtherProject;
    otherGrant.m_bCanWrite = true;
    otherGrant.m_jsPermissions = sp::Json::array({"data.read", "annotation.edit"});
    check(pMeta->putGeneric(MetaState::cfMeta(), keyUserProject(strUser, strOtherProject),
                            encodeUserProject(otherGrant)),
          "AI 导入：另一项目 annotation.edit 授权");
    AnnotationWorkspaceRecord otherWorkspace;
    otherWorkspace.m_strProjectId = strOtherProject;
    otherWorkspace.m_strPackageId = strOtherPackageId;
    otherWorkspace.m_u64SourceVersion = 1;
    otherWorkspace.m_strRawDigest = strRawDigest;
    otherWorkspace.m_strPrepState = "READY";
    otherWorkspace.i64UpdatedAtMs = i64NowMs;
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationWorkspace(strOtherProject, strOtherPackageId),
                            encodeAnnotationWorkspace(otherWorkspace)),
          "AI 导入：另一项目工作区写入");
    AnnotationEpisodeRecord otherEpisode;
    otherEpisode.m_strProjectId = strOtherProject;
    otherEpisode.m_strPackageId = strOtherPackageId;
    otherEpisode.m_u64EpisodeIndex = 0;
    otherEpisode.m_u64DraftRevision = 0;
    otherEpisode.m_strDraftJson = "[]";
    otherEpisode.m_strLeaseUserId = strUser;
    otherEpisode.m_strLeasePurpose = "annotation";
    otherEpisode.m_strLeaseTokenDigest = strLeaseDigest;
    otherEpisode.i64LeaseExpiresMs = i64NowMs + 3600000;
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationEpisode(strOtherProject, strOtherPackageId, 0),
                            encodeAnnotationEpisode(otherEpisode)),
          "AI 导入：另一项目租约写入");
    EngineResult resCross = engine.annotationAiImport(
        strOtherProject, strOtherPackageId, 0, strLeaseToken, 0, strTaskId, {strSid1},
        "ai-import-cross", strUser, Json{{"session_digest", strSessionDigest}});
    check(resCross.m_nStatus == 404 &&
              resCross.m_jsBody["error"].value("code", std::string()) == "not_found",
          "AI 导入：跨项目任务 ID -> 404 not_found（实际 " +
              std::to_string(resCross.m_nStatus) + " " + sp::dumpJson(resCross.m_jsBody) + "）");
    // 非正到期时刻不再被当作“无到期”：0 必须在租约阶段拒绝。
    otherEpisode.i64LeaseExpiresMs = 0;
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationEpisode(strOtherProject, strOtherPackageId, 0),
                            encodeAnnotationEpisode(otherEpisode)),
          "AI 导入：另一项目租约到期改为 0");
    EngineResult resZeroLease = engine.annotationAiImport(
        strOtherProject, strOtherPackageId, 0, strLeaseToken, 0, strTaskId, {strSid1},
        "ai-import-zero-lease", strUser, Json{{"session_digest", strSessionDigest}});
    check(resZeroLease.m_nStatus == 409 &&
              resZeroLease.m_jsBody["error"].value("code", std::string()) == "lease_conflict",
          "AI 导入：非正到期时刻 -> 409 lease_conflict");

    // 重启后来源仍可读：新引擎在同一个 pathRoot 上重开，领取返回草稿与来源。
    const auto optBeforeRestartRaw =
        pMeta->getGeneric(MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
    const auto optBeforeRestart =
        optBeforeRestartRaw.has_value()
            ? decodeAnnotationEpisode(*optBeforeRestartRaw)
            : std::optional<AnnotationEpisodeRecord>();
    check(optBeforeRestart.has_value(), "AI 保存：重启前读取草稿记录");
    const std::string strDraftBeforeRestart =
        optBeforeRestart.has_value() ? optBeforeRestart->m_strDraftJson : std::string();
    engine.stop();
    DistributedEngine reopened(config);
    check(reopened.start(), "AI 导入：重启引擎启动");
    waitEngineLeader(reopened, "AI 导入重启");
    const EngineResult resReopen = reopened.annotationClaim(strProject, strPackageId, 0, strUser);
    check(resReopen.m_nStatus == 201 &&
              resReopen.m_jsBody.value("ai_sources", Json::array()).size() == 2 &&
              resReopen.m_jsBody.value("draft", Json::array()).size() == 2 &&
              sp::dumpJson(resReopen.m_jsBody.value("draft", Json::array())) ==
                  strDraftBeforeRestart,
          "AI 导入：重启后领取恢复草稿与来源（实际 " + std::to_string(resReopen.m_nStatus) +
              " " + sp::dumpJson(resReopen.m_jsBody) + "）");
    const EngineResult resGet = reopened.annotationGetEpisode(strProject, strPackageId, 1, 0);
    check(resGet.m_nStatus == 200 &&
              resGet.m_jsBody.value("ai_sources", Json::array()).size() == 2,
          "AI 导入：GET episode 返回草稿来源（只读，不含令牌/正文）");
    check(sp::dumpJson(resGet.m_jsBody).find("lease_token") == std::string::npos &&
              sp::dumpJson(resGet.m_jsBody).find("model prose") == std::string::npos,
          "AI 导入：读取响应不暴露令牌或模型正文");

    const std::string strReopenLease =
        resReopen.m_jsBody.value("lease_token", std::string());
    const uint64_t u64ReopenRevision =
        resReopen.m_jsBody.value("draft_revision", uint64_t{0});
    check(!strReopenLease.empty(), "AI 导入：重启后领取拿到新令牌");

    // 正式提交：同一 episode 增加第三条来源，先制造无理由调整（提交必须拒绝），
    // 再给出理由并删除第三条（提交只采纳仍在的两条：ADJUST + ACCEPT）。
    EngineResult resThird = reopened.annotationAiImport(
        strProject, strPackageId, 0, strReopenLease, u64ReopenRevision, strTaskId, {strSid3},
        "ai-import-third", strUser, Json{{"session_digest", strSessionDigest}});
    check(resThird.m_nStatus == 200 &&
              resThird.m_jsBody.value("draft_revision", uint64_t{0}) == 7 &&
              resThird.m_jsBody.value("events", Json::array()).size() == 3,
          "AI 提交：第三条来源导入（实际 " + std::to_string(resThird.m_nStatus) + " " +
              sp::dumpJson(resThird.m_jsBody) + "）");
    Json jsThree = resThird.m_jsBody.value("events", Json::array());
    // 直接改写持久化来源的冻结标签基准，精确复现“墓碑来源基准过期”而其余来源已对齐的场景。
    const auto fnMutateStoredSourceBaseline =
        [&](const std::string &strEventId, uint64_t u64Revision) -> bool {
        const auto optRaw = metaStateForTest(reopened)->getGeneric(
            MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
        if (!optRaw.has_value()) return false;
        const auto optRec = decodeAnnotationEpisode(*optRaw);
        if (!optRec.has_value()) return false;
        Json jsStoredSources;
        try {
            jsStoredSources = sp::parseJsonStrict(optRec->m_strAiSourcesJson, "AI 来源");
        } catch (const std::exception &) {
            return false;
        }
        if (!jsStoredSources.is_array()) return false;
        bool bFound = false;
        for (Json &jsStoredSource : jsStoredSources) {
            if (!jsStoredSource.is_object() ||
                jsStoredSource.value("event_id", std::string()) != strEventId) {
                continue;
            }
            if (!jsStoredSource.contains("baseline_target")) return false;
            jsStoredSource["baseline_target"]["label_revision"] = u64Revision;
            bFound = true;
        }
        if (!bFound) return false;
        AnnotationEpisodeRecord mutated = *optRec;
        mutated.m_strAiSourcesJson = sp::dumpJson(jsStoredSources);
        return metaStateForTest(reopened)->putGeneric(
            MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0),
            encodeAnnotationEpisode(mutated));
    };
    // 仍在草稿中的陈旧来源必须继续被严格拒绝：把第一条来源的标签基准改为旧 revision，
    // 提交在预检阶段返回 409 ai_stale，且不发布、不推进。
    const std::string strRetainedEventId = jsThree[0].value("event_id", std::string());
    check(fnMutateStoredSourceBaseline(strRetainedEventId, u64LabelRevision - 1),
          "AI 提交：构造仍然保留的陈旧来源");
    EngineResult resSubmitRetainedStale = reopened.annotationSubmit(
        strProject, strPackageId, 0, strReopenLease, 7, 1, "ai-submit-retained-stale",
        Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
    check(resSubmitRetainedStale.m_nStatus == 409 &&
              resSubmitRetainedStale.m_jsBody["error"].value("code", std::string()) ==
                  "ai_stale",
          "AI 提交：仍在草稿中的陈旧来源 -> 409 ai_stale（实际 " +
              std::to_string(resSubmitRetainedStale.m_nStatus) + " " +
              sp::dumpJson(resSubmitRetainedStale.m_jsBody) + "）");
    check(fnMutateStoredSourceBaseline(strRetainedEventId, u64LabelRevision),
          "AI 提交：恢复仍保留来源的标签基准");
    Json jsNoReasonSubmit = jsThree;
    jsNoReasonSubmit[0]["note"] = "无理由提交";
    EngineResult resSaveRequired = reopened.annotationSaveDraftAi(
        strProject, strPackageId, 0, strReopenLease, 7, jsNoReasonSubmit, Json::object(),
        Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
    check(resSaveRequired.m_nStatus == 200 &&
              resSaveRequired.m_jsBody.value("draft_revision", uint64_t{0}) == 8 &&
              resSaveRequired.m_jsBody.value("review_required_event_ids", Json::array()).size() == 1,
          "AI 提交：无理由调整标记 review_required");
    EngineResult resSubmitRequired = reopened.annotationSubmit(
        strProject, strPackageId, 0, strReopenLease, 8, 1, "ai-submit-required",
        Json::object(), strUser, Json{{"session_digest", strSessionDigest}});
    check(resSubmitRequired.m_nStatus == 422 &&
              resSubmitRequired.m_jsBody["error"].value("code", std::string()) ==
                  "ai_invalid_result",
          "AI 提交：调整缺少当前修订理由 -> 422 且不发布（实际 " +
              std::to_string(resSubmitRequired.m_nStatus) + " " +
              sp::dumpJson(resSubmitRequired.m_jsBody) + "）");
    const auto optAfterRequiredRaw = metaStateForTest(reopened)->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
    const auto optAfterRequired =
        optAfterRequiredRaw.has_value()
            ? decodeAnnotationEpisode(*optAfterRequiredRaw)
            : std::optional<AnnotationEpisodeRecord>();
    check(optAfterRequired.has_value() && optAfterRequired->m_u64DraftRevision == 8 &&
              optAfterRequired->m_u64PublishedVersion == 1 &&
              !optAfterRequired->m_strLeaseTokenDigest.empty(),
          "AI 提交：理由拒绝不发布、不推进、不丢租约");

    Json jsFinalEvents = Json::array();
    jsFinalEvents.push_back(jsThree[0]);
    jsFinalEvents.push_back(jsThree[1]);
    jsFinalEvents[0]["note"] = "最终调整";
    Json jsFinalReasons = Json::object();
    jsFinalReasons[strEvent0] = "最终调整理由";
    EngineResult resSaveFinal = reopened.annotationSaveDraftAi(
        strProject, strPackageId, 0, strReopenLease, 8, jsFinalEvents, Json::object(),
        jsFinalReasons, strUser, Json{{"session_digest", strSessionDigest}});
    check(resSaveFinal.m_nStatus == 200 &&
              resSaveFinal.m_jsBody.value("draft_revision", uint64_t{0}) == 9 &&
              resSaveFinal.m_jsBody.value("ai_sources", Json::array()).size() == 3,
          "AI 提交：有理由调整并删除第三条来源");
    // 已删除来源（墓碑）的冻结基准在该项目标签 revision 前进后过期，但它已不在草稿事件中：
    // 提交应跳过其基准复核与采纳，不得阻断仍对齐来源的发布。
    const std::string strTombstoneEventId = jsThree[2].value("event_id", std::string());
    check(fnMutateStoredSourceBaseline(strTombstoneEventId, u64LabelRevision - 1),
          "AI 提交：将墓碑来源基准改为过期 revision");
    EngineResult resSubmit = reopened.annotationSubmit(
        strProject, strPackageId, 0, strReopenLease, 9, 1, "ai-submit-ok", Json::object(),
        strUser, Json{{"session_digest", strSessionDigest}});
    check(resSubmit.m_nStatus == 201 &&
              resSubmit.m_jsBody.value("version", uint64_t{0}) == 2 &&
              !resSubmit.m_jsBody.value("submission_id", std::string()).empty() &&
              resSubmit.m_jsBody.value("ai_adoptions", Json::array()).size() == 2,
          "AI 提交：发布成功并写入两条采纳事实（ADJUST + ACCEPT）");
    const Json jsAdoptions = resSubmit.m_jsBody.value("ai_adoptions", Json::array());
    bool bHasAdjust = false;
    bool bHasAccept = false;
    for (const Json &jsAdoption : jsAdoptions) {
        const std::string strAction = jsAdoption.value("action", std::string());
        bHasAdjust = bHasAdjust || strAction == "ADJUST";
        bHasAccept = bHasAccept || strAction == "ACCEPT";
    }
    check(jsAdoptions.size() == 2 && bHasAdjust && bHasAccept,
          "AI 提交：ACCEPT/ADJUST 与服务端派生一致，删除的来源不采纳");
    const std::string strAdoptionPrefix = "ai/adoption/" + sp::engine::encodeSegment(strProject) +
                                          "/" + sp::engine::encodeSegment(strPackageId) + "/";
    auto vAdoptionRows =
        metaStateForTest(reopened)->scanGenericWithKeys(MetaState::cfMeta(), strAdoptionPrefix);
    check(vAdoptionRows.size() == 1, "AI 提交：同一 submission 只写一条采纳事实记录");
    const auto optAfterSubmitRaw = metaStateForTest(reopened)->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
    const auto optAfterSubmit =
        optAfterSubmitRaw.has_value() ? decodeAnnotationEpisode(*optAfterSubmitRaw)
                                      : std::optional<AnnotationEpisodeRecord>();
    check(optAfterSubmit.has_value() && optAfterSubmit->m_u64PublishedVersion == 2 &&
              optAfterSubmit->m_strDraftJson.empty() &&
              optAfterSubmit->m_strAiSourcesJson.empty(),
          "AI 提交：发布版本推进且草稿/来源清理与发布同批");
    EngineResult resSubmitReplay = reopened.annotationSubmit(
        strProject, strPackageId, 0, strReopenLease, 9, 1, "ai-submit-ok", Json::object(),
        strUser, Json{{"session_digest", strSessionDigest}});
    check(resSubmitReplay.m_nStatus == 201 &&
              resSubmitReplay.m_jsBody.value("submission_id", std::string()) ==
                  resSubmit.m_jsBody.value("submission_id", std::string()) &&
              metaStateForTest(reopened)
                      ->scanGenericWithKeys(MetaState::cfMeta(), strAdoptionPrefix)
                      .size() == 1,
          "AI 提交：同键重放返回原事实且不重复采纳/QC");
    reopened.stop();
}

void testAnnotationRebindPreview(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-rebind-preview";
    const std::string strPackageId(32, 'a');
    const std::string strPreviewId(32, 'b');
    const std::string strOldIndex(32, 'c');
    const std::string strNewIndex(32, 'd');
    const std::string strCamera(32, 'e');
    const std::string strRawDigest = sp::sha256Hex("rebind-raw-map");
    const std::string strOldManifest = sp::sha256Hex("rebind-old-manifest");
    const std::string strNewManifest = sp::sha256Hex("rebind-new-manifest");
    const std::string strOldIndexSha = sp::sha256Hex("rebind-old-index");
    const std::string strNewIndexSha = sp::sha256Hex("rebind-new-index");
    const std::string strCameraSha = sp::sha256Hex("rebind-camera");
    const int64_t i64NowMs = 1700000000123;

    fs::remove_all(pathRoot / "annotation-rebind-preview");
    sp::Config config = makeEngineConfig(pathRoot / "annotation-rebind-preview");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "预览重绑：引擎启动");
    waitEngineLeader(engine, "预览重绑");
    MetaState *pMeta = metaStateForTest(engine);

    const auto fnSeedObject = [&](const std::string &strBlobId, const std::string &strSha) {
        ObjectRecord object;
        object.m_strObjectId = strBlobId;
        object.m_strTenant = strProject;
        object.m_u64Size = 12;
        object.m_u32ChunkCount = 1;
        object.m_u64Version = 1;
        object.m_strSha256 = strSha;
        object.m_eState = ObjectState::kCommitted;
        object.i64CreatedAtMs = 1;
        check(pMeta->putObject(object), "预览重绑：写对象 " + strBlobId);
    };
    fnSeedObject(strOldIndex, strOldIndexSha);
    fnSeedObject(strNewIndex, strNewIndexSha);
    fnSeedObject(strCamera, strCameraSha);

    PackageStore sourcePackage;
    sourcePackage.m_strPackageId = strPackageId;
    sourcePackage.m_strProjectId = strProject;
    sourcePackage.m_u64NextVersion = 2;
    sourcePackage.m_u64LatestVersion = 1;
    sourcePackage.m_strCreatedAt = "2026-01-01T00:00:00Z";
    pMeta->putPackageMeta(strPackageId, packageToJson(sourcePackage));
    PackageStore previewPackage;
    previewPackage.m_strPackageId = strPreviewId;
    previewPackage.m_strProjectId = strProject;
    previewPackage.m_u64NextVersion = 3;
    previewPackage.m_u64LatestVersion = 2;
    previewPackage.m_strCreatedAt = "2026-01-01T00:00:00Z";
    pMeta->putPackageMeta(strPreviewId, packageToJson(previewPackage));

    const auto fnManifest = [&](const std::string &strIndexBlobId) {
        return sp::Json{{"metadata", sp::Json::object()},
                        {"entries",
                         sp::Json::array(
                             {{{"path", "previews/index.json"},
                               {"role", "auxiliary"},
                               {"blob_id", strIndexBlobId}},
                              {{"path", "previews/episodes/000000/cam0.mp4"},
                               {"role", "auxiliary"},
                               {"blob_id", strCamera},
                               {"sha256", strCameraSha}}})}};
    };
    const auto fnSeedVersion = [&](uint64_t u64Version, const std::string &strIndexBlobId,
                                   const std::string &strManifestDigest) {
        VersionStore version;
        version.m_strPackageId = strPreviewId;
        version.m_u64Version = u64Version;
        version.m_u64ExpectedParent = u64Version > 1 ? u64Version - 1 : 0;
        version.m_strState = "PUBLISHED";
        version.m_strNote = "rebind";
        version.m_optSource = sp::Json{{"package_id", strPackageId}, {"version", 1}};
        version.m_optManifest = fnManifest(strIndexBlobId);
        version.m_strManifestDigest = strManifestDigest;
        version.m_strCreatedAt = "2026-01-01T00:00:00Z";
        version.m_strPublishedAt = "2026-01-01T00:00:01Z";
        check(pMeta->putPackageVersion(strPreviewId, u64Version,
                                       sp::dumpJson(versionToJson(version, 2))),
              "预览重绑：预览版本 " + std::to_string(u64Version));
    };
    fnSeedVersion(1, strOldIndex, strOldManifest);
    fnSeedVersion(2, strNewIndex, strNewManifest);

    AnnotationWorkspaceRecord workspace;
    workspace.m_strProjectId = strProject;
    workspace.m_strPackageId = strPackageId;
    workspace.m_u64SourceVersion = 1;
    workspace.m_strRawDigest = strRawDigest;
    workspace.m_strPrepState = "READY";
    workspace.m_strTaskId = "task-rebind";
    workspace.m_u64PrepRevision = 7;
    workspace.m_strPreviewPackageId = strPreviewId;
    workspace.m_u64PreviewVersion = 1;
    workspace.m_strIndexBlobId = strOldIndex;
    workspace.m_nProgress = 100;
    workspace.i64UpdatedAtMs = 111;
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationWorkspace(strProject, strPackageId),
                            encodeAnnotationWorkspace(workspace)),
          "预览重绑：工作区记录");
    AnnotationEpisodeRecord episode;
    episode.m_strProjectId = strProject;
    episode.m_strPackageId = strPackageId;
    episode.m_u64EpisodeIndex = 0;
    episode.m_u64PublishedVersion = 1;
    episode.m_u64DraftRevision = 4;
    episode.m_strDraftJson = "[]";
    episode.m_strAnnotatorId = "annotator-rebind";
    episode.m_u64ReviewSeq = 2;
    const std::string strEpisodeJson = encodeAnnotationEpisode(episode);
    check(pMeta->putGeneric(MetaState::cfMeta(),
                            keyAnnotationEpisode(strProject, strPackageId, 0), strEpisodeJson),
          "预览重绑：标注记录");

    const std::string strCommand = cmd::encodeRebindAnnotationPreviewV1(
        strProject, strPackageId, strPreviewId, 1, 2, strOldIndex, strNewIndex, 7,
        strRawDigest, strPackageId, 1, strOldManifest, strNewManifest, strOldIndexSha,
        strNewIndexSha, i64NowMs);
    sp::Json jsApplied = sp::parseJsonStrict(
        applyCommandForTest(engine, strCommand), "预览重绑 apply");
    check(jsApplied.value("ok", false),
          "预览重绑：apply 成功（实际 " + sp::dumpJson(jsApplied) + "）");

    const auto optAfterRaw = pMeta->getGeneric(MetaState::cfMeta(),
                                               keyAnnotationWorkspace(strProject, strPackageId));
    const auto optAfter =
        optAfterRaw.has_value() ? decodeAnnotationWorkspace(*optAfterRaw)
                                : std::optional<AnnotationWorkspaceRecord>();
    check(optAfter.has_value() && optAfter->m_strPrepState == "READY" &&
              optAfter->m_strPreviewPackageId == strPreviewId &&
              optAfter->m_u64PreviewVersion == 2 &&
              optAfter->m_strIndexBlobId == strNewIndex &&
              optAfter->m_u64PrepRevision == 8 && optAfter->i64UpdatedAtMs == i64NowMs &&
              optAfter->m_u64SourceVersion == 1 && optAfter->m_strRawDigest == strRawDigest &&
              optAfter->m_strTaskId == "task-rebind" && optAfter->m_nProgress == 100,
          "预览重绑：只更新预览版本/索引/时间戳/修订号，其它字段保持");
    const auto optOldAfter = pMeta->getPackageVersion(strPreviewId, 1);
    check(optOldAfter.has_value() &&
              sp::parseJsonStrict(*optOldAfter, "old preview").value("state", "") ==
                  "PUBLISHED",
          "预览重绑：原预览版本仍保留");
    const auto optEpisodeAfterRaw = pMeta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProject, strPackageId, 0));
    check(optEpisodeAfterRaw.has_value() && *optEpisodeAfterRaw == strEpisodeJson,
          "预览重绑：标注/审核/质量记录未被改写");

    sp::Json jsReplay = sp::parseJsonStrict(
        applyCommandForTest(engine, strCommand), "预览重绑 replay");
    check(!jsReplay.value("ok", true) &&
              jsReplay.value("code", std::string()) == "preview_rebind_conflict",
          "预览重绑：旧 CAS 元组重放被拒绝且不回退工作区");
    const auto optAfterReplayRaw = pMeta->getGeneric(
        MetaState::cfMeta(), keyAnnotationWorkspace(strProject, strPackageId));
    check(optAfterReplayRaw.has_value() &&
              decodeAnnotationWorkspace(*optAfterReplayRaw)->m_u64PreviewVersion == 2,
          "预览重绑：拒绝后工作区仍是新版本");
    engine.stop();
}

int runEngineAnnotationUnitTests(const fs::path &pathRoot) {
    // B5-6.1-07（D1）：入口校验 + 历史兼容（读取/旧日志重放/快照恢复不追溯拒绝）。
    testManifestPathEntryValidation(pathRoot);
    testHistoricalManifestPathCompatibility(pathRoot);
    testMalformedAnnotationManifestDoesNotHalt(pathRoot);
    testAnnotationSubmitDeterminism(pathRoot);
    testAnnotationSubmitRejectsEmptyIdentity(pathRoot);
    testAnnotationClaimConditionalUpdate(pathRoot);
    testAnnotationWorkspaceCasGuard(pathRoot);
    testAnnotationPublishedEventsUnreadable(pathRoot);
    testAnnotationSubmitMigratesV1Entry(pathRoot);
    testAnnotationSubmitLineageOutbox(pathRoot);
    testAnnotationReviewAtomicAndQcStale(pathRoot);
    testAnnotationDigestPathFromCommand(pathRoot);
    testAnnotationClaimKeepsReviewSeq(pathRoot);
    // SR1110-R04：审核历史分页只越过已消费记录（方案 §6）。
    testAnnotationReviewPaginationConsumesOnlyReturnedRecords(pathRoot);
    testAnnotationReviewPaginationReadErrors(pathRoot);
    // B5-6.4-01..04：元数据与引擎失败边界。
    testAnnotationSubmitDraftRevisionBinding(pathRoot);
    testAnnotationClaimWritesOnlyEpisodeAndRotatesLease(pathRoot);
    testAnnotationReleaseParsesApplyResult(pathRoot);
    testAnnotationWorkspaceRawFreeze(pathRoot);
    // 本地诊断：READY 工作区预览重绑只切 preview_version/index_blob_id 与 prep_revision。
    testAnnotationRebindPreview(pathRoot);
    testAnnotationLeaseExpiryUpperBound(pathRoot);
    testAnnotationWorkflowGates(pathRoot);
    testAnnotationQualitySubmissionFreeze(pathRoot);
    testAnnotationAiImportProvenance(pathRoot);
    std::cout << (g_nEngineFailures == 0 ? "引擎全部通过" : "引擎存在失败") << ": "
              << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    return g_nEngineFailures;
}

int main() {
    // 子进程模式（testTickerFailStopRealExitCode 会以本二进制重入）：必须在任何用例之前判断。
    if (const char *szFailStopRoot = std::getenv("SP_ENGINE_UNIT_TICKER_FAILSTOP");
        szFailStopRoot != nullptr && *szFailStopRoot != '\0') {
        return runEngineUnitTickerFailStopChild(std::filesystem::path(szFailStopRoot));
    }
    // 现场预置入口：命中环境变量时只写现场并退出（python 集成用例的调用方式）。
    if (seedLegacyProjectsForTest()) {
        return 0;
    }
    if (seedRepairSnapshotForTest()) {
        return 0;
    }
    if (seedLegacyManifestForTest()) {
        return 0;
    }
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const std::filesystem::path pathRoot =
        (szRoot != nullptr && *szRoot != '\0') ? std::filesystem::path(szRoot)
                                               : std::filesystem::path("/tmp/sp-engine-unit");
    return runEngineAnnotationUnitTests(pathRoot) == 0 ? 0 : 1;
}
