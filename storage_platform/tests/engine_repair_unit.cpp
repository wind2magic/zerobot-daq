// 离线快照重建与修复工具（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// 「存量数据处置」情况 A/B：rebuild-snapshot 的纯逻辑用例（不起服务）。
//
// 判据：
//   1. 边界取 lastApplied / termAt(lastApplied)（不是 snapshot_index）；
//   2. 四个数值键族——含 >=128 的二进制键（be32/be64）——在导出的快照里逐族计数与
//      MetaState 完全一致：导出无损、键布局未坏；
//   3. 描述符与边界在一个批次里替换旧快照正文（v2 正文键消失、描述符出现）；
//   4. 幂等：同状态重复执行得到同一路径、同一摘要、同一键族计数；
//   5. 坏键现场（M > 0）拒绝重建（退出码 2），Raft 库与快照文件都不变；
//   6. 数据目录 / meta / raft 缺失 → 未完成（退出码 1），且不创建任何文件（含实例锁）。
//
// 判别性：
//   - 把"新快照键族计数与 MetaState 逐项一致"的复验去掉 → 第 2 条不再被拦；
//   - 把导出边界从 lastApplied 改成 snapshotIndex → 第 1 条失败；
//   - 去掉存在性检查之前的判定顺序（先取实例锁再校验现场）→ 第 6 条的"不创建任何文件"失败。
void testRebuildSnapshotOffline(const fs::path &pathRoot) {
    using namespace sp::engine;
    // ---- 现场 A：完好的 MetaState（四族齐全，含 >=128 的二进制键）+ Raft 边界 ----
    const fs::path pathScene = pathRoot / "rebuild-snapshot-scene";
    fs::remove_all(pathScene);
    const sp::Config configScene = makeEngineConfig(pathScene);
    const std::string strValue = sp::dumpJson({{"v", 1}});
    uint64_t u64ChunkKeys = 0;
    uint64_t u64VersionKeys = 0;
    uint64_t u64EpisodeKeys = 0;
    uint64_t u64ReviewKeys = 0;
    {
        MetaState state(configScene, "node-1");
        state.open();
        // 0x80/0x81/0xC8/0xFF 是触发边界：旧格式快照会把这些字节替换成 U+FFFD。
        for (const uint64_t u64KeyValue : {0ULL, 47ULL, 128ULL, 129ULL, 200ULL, 255ULL}) {
            check(state.putPackageVersion("pkg-1", u64KeyValue, strValue),
                  "重建：写入合法版本键（含 >=128 的二进制键）");
            ++u64VersionKeys;
            check(state.putGeneric(
                      MetaState::cfMeta(),
                      keyObjectChunk("obj-1", static_cast<uint32_t>(u64KeyValue)), strValue),
                  "重建：写入合法块引用键（含 >=128 的块序号）");
            ++u64ChunkKeys;
        }
        for (const uint64_t u64Episode : {127ULL, 128ULL, 129ULL}) {
            check(state.putGeneric(MetaState::cfMeta(),
                                   keyAnnotationEpisode("proj/1", "pkg-1", u64Episode), strValue),
                  "重建：写入合法 episode 键");
            ++u64EpisodeKeys;
            check(state.putGeneric(MetaState::cfMeta(),
                                   keyAnnotationReview("proj/1", "pkg-1", u64Episode, 200), strValue),
                  "重建：写入合法 review 键");
            ++u64ReviewKeys;
        }
        state.close();
    }
    {
        // 旧快照是 **v2 正文**（无 format:3 描述符）：重建必须把它换成文件式描述符。
        RaftLog log(configScene, "node-1");
        log.open();
        log.setCurrentTerm(2);
        check(log.saveSnapshot("{\"s\":1}", 3, 2), "重建：保存旧正文快照");
        check(log.append({{2, 4, "{}"}, {2, 5, "{}"}}), "重建：追加已应用日志到 5");
        check(log.setCommitIndex(5), "重建：持久化提交边界 5");
        check(log.setLastApplied(5), "重建：持久化已应用边界 5");
        log.close();
    }
    const OfflineSnapshotRebuild rebuild = rebuildOfflineSnapshot(configScene);
    check(rebuild.m_bComplete, "重建：流程跑完");
    check(rebuild.m_nExitCode == 0 && rebuild.m_bHealthy,
          "重建：完好 MetaState → 退出码 0 且健康");
    const sp::Json jsReport = rebuild.m_jsReport;
    const sp::Json jsBefore = jsReport.value("snapshot_before", sp::Json::object());
    check(jsBefore.value("source", std::string()) == "raft_body",
          "重建：识别出旧快照是 Raft 库里的正文");
    const sp::Json jsAfter = jsReport.value("snapshot_after", sp::Json::object());
    check(jsAfter.value("index", 0ULL) == 5ULL, "重建：边界 index = lastApplied");
    check(jsAfter.value("term", 0ULL) == 2ULL, "重建：边界 term = termAt(lastApplied)");
    check(jsAfter.value("verified", true) == true, "重建：新快照通过复验");
    const sp::Json jsFamilies = jsAfter.value("key_families", sp::Json::object());
    check(jsFamilies.value("object_chunk_ref", 0ULL) == u64ChunkKeys,
          "重建：object/chunk 键族计数与 MetaState 一致（>=128 的二进制键无损）");
    check(jsFamilies.value("package_version", 0ULL) == u64VersionKeys,
          "重建：package/version 键族计数与 MetaState 一致");
    check(jsFamilies.value("annotation_episode", 0ULL) == u64EpisodeKeys,
          "重建：annotation/episode 键族计数与 MetaState 一致");
    check(jsFamilies.value("annotation_review", 0ULL) == u64ReviewKeys,
          "重建：annotation/review 键族计数与 MetaState 一致");
    check(jsAfter.value("bad_keys", 1ULL) == 0ULL, "重建：新快照不含坏键");
    check(jsAfter.value("records", 0ULL) > 0ULL, "重建：新快照记录数非零");
    check(jsReport.value("overall", sp::Json::object()).value("action", std::string()) == "rebuilt",
          "重建：摘要标注动作为 rebuilt");
    // 摘要脱敏：只含边界/计数/字节数，不含业务值。
    check(sp::canonicalJson(jsReport).find("proj/1") == std::string::npos,
          "重建：摘要不含业务键明文（只给计数）");

    // 描述符与边界已发布，旧正文键被同一批次替换。
    {
        RaftLog log(configScene, "node-1");
        log.open();
        const auto optDesc = log.loadSnapshotFile();
        check(optDesc.has_value(), "重建：format:3 描述符已发布");
        if (optDesc.has_value()) {
            check(optDesc->m_desc.m_u64Index == 5ULL && optDesc->m_desc.m_u64Term == 2ULL,
                  "重建：描述符边界 = lastApplied/termAt(lastApplied)");
            check(optDesc->m_desc.m_strPath == jsAfter.value("path", std::string()),
                  "重建：描述符路径与摘要一致");
            check(optDesc->m_desc.m_strSha256 == jsAfter.value("sha256", std::string()),
                  "重建：描述符摘要与摘要字段一致");
            check(optDesc->m_desc.m_u64CommitIndex == 5ULL, "重建：描述符提交边界 = commitIndex");
        }
        const auto optBody = log.loadSnapshot();
        check(!optBody.has_value() || optBody->empty(), "重建：旧正文快照键已被替换");
        check(log.snapshotIndex() == 5ULL && log.snapshotTerm() == 2ULL,
              "重建：Raft 快照边界已推进到重建边界");
        log.close();
    }
    const std::string strSnapshotPath = jsAfter.value("path", std::string());
    check(fs::is_regular_file(strSnapshotPath), "重建：新快照文件存在");
    const auto fnReadBytes = [](const std::string &strPath) {
        std::ifstream inStream(strPath, std::ios::binary);
        std::string strOut;
        char arrBuffer[4096];
        while (inStream.read(arrBuffer, sizeof(arrBuffer)) || inStream.gcount() > 0) {
            strOut.append(arrBuffer, static_cast<size_t>(inStream.gcount()));
        }
        return strOut;
    };
    const std::string strSnapshotBytes = fnReadBytes(strSnapshotPath);
    // 幂等：同状态重复执行 → 同一路径、同一摘要、同一键族计数、同一份字节。
    const OfflineSnapshotRebuild rebuildAgain = rebuildOfflineSnapshot(configScene);
    check(rebuildAgain.m_nExitCode == 0 && rebuildAgain.m_bHealthy,
          "重建：重复执行仍成功（幂等）");
    check(rebuildAgain.m_jsReport["snapshot_after"] == jsAfter,
          "重建：重复执行的 snapshot_after 逐字段一致");
    {
        RaftLog log(configScene, "node-1");
        log.open();
        const auto optDesc = log.loadSnapshotFile();
        check(optDesc.has_value() && optDesc->m_desc.m_strPath == strSnapshotPath,
              "重建：重复执行得到同一快照路径");
        log.close();
    }
    check(fnReadBytes(strSnapshotPath) == strSnapshotBytes,
          "重建：重复执行不改变快照文件内容");

    // ---- 现场 B：MetaState 含坏键（0x80 已被替换成 U+FFFD）→ 拒绝重建，现场不变 ----
    const fs::path pathBad = pathRoot / "rebuild-snapshot-bad";
    fs::remove_all(pathBad);
    const sp::Config configBad = makeEngineConfig(pathBad);
    {
        MetaState state(configBad, "node-1");
        state.open();
        std::string strReplaced = keyPackageVersion("pkg-bad", 128);
        strReplaced.replace(strReplaced.size() - 1, 1, "\xEF\xBF\xBD");
        check(state.putGeneric(MetaState::cfMeta(), strReplaced, strValue),
              "重建：写入被替换（U+FFFD）的版本键");
        state.close();
    }
    {
        RaftLog log(configBad, "node-1");
        log.open();
        check(log.saveSnapshot("{\"s\":1}", 1, 1), "重建：坏键现场保存旧正文快照");
        check(log.append({{1, 2, "{}"}}), "重建：坏键现场追加日志");
        check(log.setCommitIndex(2) && log.setLastApplied(2), "重建：坏键现场持久化边界");
        log.close();
    }
    const OfflineSnapshotRebuild rebuildBad = rebuildOfflineSnapshot(configBad);
    check(rebuildBad.m_bComplete && rebuildBad.m_nExitCode == 2,
          "重建：MetaState 含坏键 → 完成但异常（退出码 2）");
    check(!rebuildBad.m_bHealthy, "重建：含坏键现场绝不给出健康报告");
    const sp::Json jsProblemsBad =
        rebuildBad.m_jsReport["overall"].value("problems", sp::Json::array());
    check(!jsProblemsBad.empty() && jsProblemsBad[0].is_string() &&
              jsProblemsBad[0].get<std::string>().find("MetaState") != std::string::npos,
          "重建：拒绝理由取自 MetaState 一致性判定（先于导出，而不是先导出再复验）");
    check(rebuildBad.m_jsReport.value("snapshot_after", sp::Json::object()).empty(),
          "重建：拒绝时不得给出【新快照】分项");
    {
        RaftLog log(configBad, "node-1");
        log.open();
        check(!log.loadSnapshotFile().has_value(), "重建：拒绝后不得发布描述符");
        check(log.snapshotIndex() == 1ULL && log.snapshotTerm() == 1ULL,
              "重建：拒绝后 Raft 快照边界不变");
        const auto optBody = log.loadSnapshot();
        check(optBody.has_value() && *optBody == "{\"s\":1}", "重建：拒绝后旧正文快照逐字节不变");
        log.close();
    }
    check(!fs::exists(snapshotDirForRoot(pathBad)), "重建：拒绝后不留下任何新快照文件");

    // ---- 现场 C：数据目录 / meta / raft 缺失 → 未完成，且不创建任何文件 ----
    const fs::path pathAbsent = pathRoot / "rebuild-snapshot-absent";
    fs::remove_all(pathAbsent);
    const OfflineSnapshotRebuild rebuildAbsent = rebuildOfflineSnapshot(makeEngineConfig(pathAbsent));
    check(rebuildAbsent.m_nExitCode == 1 && !rebuildAbsent.m_bComplete,
          "重建：数据目录不存在 → 未完成（退出码 1）");
    check(!fs::exists(pathAbsent), "重建：数据目录不存在时不创建任何目录");

    const fs::path pathNoMeta = pathRoot / "rebuild-snapshot-nometa";
    fs::remove_all(pathNoMeta);
    fs::create_directories(pathNoMeta);
    const OfflineSnapshotRebuild rebuildNoMeta = rebuildOfflineSnapshot(makeEngineConfig(pathNoMeta));
    check(rebuildNoMeta.m_nExitCode == 1, "重建：缺元数据库 → 未完成（退出码 1）");
    check(!fs::exists(pathNoMeta / "instance.lock"),
          "重建：缺元数据库时不取实例锁（判定先于任何写入）");
    check(fs::is_empty(pathNoMeta), "重建：缺元数据库时现场仍为空目录");

    const fs::path pathNoRaft = pathRoot / "rebuild-snapshot-noraft";
    fs::remove_all(pathNoRaft);
    {
        MetaState state(makeEngineConfig(pathNoRaft), "node-1");
        state.open();
        check(state.putPackageVersion("pkg-1", 128, strValue), "重建：缺 raft 现场写入版本键");
        state.close();
    }
    const OfflineSnapshotRebuild rebuildNoRaft = rebuildOfflineSnapshot(makeEngineConfig(pathNoRaft));
    check(rebuildNoRaft.m_nExitCode == 1, "重建：缺 Raft 库 → 未完成（退出码 1）");
    check(!fs::exists(pathNoRaft / "instance.lock"),
          "重建：缺 Raft 库时不取实例锁（判定先于任何写入）");
    check(!fs::exists(snapshotDirForRoot(pathNoRaft)), "重建：缺 Raft 库时不产出快照文件");
}

// 「存量数据处置」情况 D：repair-snapshot 的纯逻辑用例（不起服务）。
//
// 判据：
//   1. **容忍重复键**：两个不同的原始键（版本 128/129、块序号 128/129）被替换成同一段键
//      文本；工具必须同时保留两条、用各自的值重建出两个不同的原键（常规 JSON 解析会把
//      重复键折叠成一条，静默丢掉一半）；
//   2. dry-run 只报告不写盘：退出码 2、raft/ 与 meta/ 逐字节不变；
//   3. --apply 写回 v2：四族键数 = 完好 + 重建，正文可被 parseJsonStrict 解析（无重复键）
//      且可被 restoreSnapshotJson 恢复，恢复后四族键逐项读回；
//   4. 冲突条目如实报告：值与键里幸存字节不一致 → conflicts 计入且拒绝写回，现场不变；
//   5. 含 U+FFFD 但不属于四个数值键族的键 → 拒绝修复（设计「通用规则」）；
//   6. 不复活墓碑：恢复后被删除对象的墓碑值逐字节不变（绝不改成 COMMITTED）；
//   7. 缺数据目录 / meta / raft → 未完成（退出码 1）且不创建任何文件；服务持锁时拒绝。
//
// 判别性：
//   - 把容忍重复键的 SAX 解析换回 parseJsonStrict → 判据 1 失败（重复键被拒）；
//   - 去掉"污染键与重建键逐字节对照" → 判据 4 不再被拦（会写出错误的键）；
//   - 去掉 dry-run 分支（无条件写回）→ 判据 2 的"现场逐字节不变"失败；
//   - 去掉"损坏键不属于四个数值键族即拒绝" → 判据 5 失败。
void testRepairSnapshotOffline(const fs::path &pathRoot) {
    using namespace sp::engine;
    const auto fnVersionJson = [](uint64_t u64Version) {
        return sp::dumpJson({{"package_id", "pkg-1"}, {"version", u64Version}, {"state", "DRAFT"}});
    };
    const auto fnChunkJson = [](uint32_t u32Index) {
        return sp::dumpJson({{"index", u32Index},
                             {"chunk_id", "chunk-" + std::to_string(u32Index)},
                             {"length", 1024}});
    };
    const std::string strEpisodeJson = sp::dumpJson({{"project_id", "proj-1"},
                                                     {"package_id", "pkg-1"},
                                                     {"episode_index", 130},
                                                     {"published_version", 129}});
    const std::string strReviewJson = sp::dumpJson({{"project_id", "proj-1"},
                                                    {"package_id", "pkg-1"},
                                                    {"episode_index", 130},
                                                    {"review_seq", 131},
                                                    {"verdict", "approved"}});
    const std::string strProjectJson =
        sp::dumpJson({{"project_id", "proj-1"}, {"project_name", "情况D演示项目"}});
    const std::string strTombstoneJson = sp::dumpJson({{"object_id", "obj-deleted"},
                                                       {"tenant", "proj-1"},
                                                       {"state", "DELETED"},
                                                       {"size", 0}});

    // ---- 现场 A：MetaState 已被污染（曾成功恢复过损坏快照）+ Raft 库里是损坏的旧格式正文 ----
    const fs::path pathScene = pathRoot / "repair-snapshot-scene";
    fs::remove_all(pathScene);
    const sp::Config configScene = makeEngineConfig(pathScene);
    std::vector<std::pair<std::string, std::string>> vEntries;
    vEntries.emplace_back(keyPackageVersion("pkg-1", 128), fnVersionJson(128));
    vEntries.emplace_back(keyPackageVersion("pkg-1", 129), fnVersionJson(129));
    vEntries.emplace_back(keyObjectChunk("obj-1", 128), fnChunkJson(128));
    vEntries.emplace_back(keyObjectChunk("obj-1", 129), fnChunkJson(129));
    vEntries.emplace_back(keyAnnotationEpisode("proj-1", "pkg-1", 130), strEpisodeJson);
    vEntries.emplace_back(keyAnnotationReview("proj-1", "pkg-1", 130, 131), strReviewJson);
    vEntries.emplace_back(keyProject("proj-1"), strProjectJson);
    vEntries.emplace_back(keyObject("obj-deleted"), strTombstoneJson);
    const std::string strLegacy = legacySnapshotBody(vEntries, 5, 2);
    const std::string strPollutedVersion = polluteKeyBytes(keyPackageVersion("pkg-1", 128));
    const std::string strPollutedChunk = polluteKeyBytes(keyObjectChunk("obj-1", 128));
    // 根因自证：正文含 U+FFFD、原始键的字节序列不再出现、同一段被污染的键名出现两次。
    // **判据只能是原始字节序列**：把原始键再 dump 一次得到的转义文本与污染后的形状**一致**
    //（0x80 在转义时同样被替换成 U+FFFD），这正是本缺陷不可逆、必须用值重建的原因。
    // 计数按 JSON 转义后的键文本（dumpJson 把 be64 里的 NUL 写成 \u0000，裸字节不是正文形状）。
    const std::string strPollutedVersionJson = sp::dumpJson(strPollutedVersion);
    const std::string strPollutedChunkJson = sp::dumpJson(strPollutedChunk);
    check(strLegacy.find("\xEF\xBF\xBD") != std::string::npos,
          "修复：旧格式正文含 U+FFFD（复现替换）");
    check(strLegacy.find(keyPackageVersion("pkg-1", 128)) == std::string::npos &&
              strLegacy.find(keyPackageVersion("pkg-1", 129)) == std::string::npos,
          "修复：正文里已找不到原始版本键的字节序列（替换不可逆）");
    check(strPollutedVersion == polluteKeyBytes(keyPackageVersion("pkg-1", 129)),
          "修复：版本 128 与 129 的键被替换成同一段文本（撞键形态）");
    check(countOccurrences(strLegacy, strPollutedVersionJson) == 2 &&
              countOccurrences(strLegacy, strPollutedChunkJson) == 2,
          "修复：同一段被污染的键名在正文里各出现两次（重复键必须被容忍）");
    {
        // 被污染的 MetaState：预置"恢复时落下的错误键"。本工具不从 MetaState 取源，也绝不
        // 写它——用例在 dry-run 与 --apply 之后都断言 meta/ 逐字节不变。
        MetaState state(configScene, "node-1");
        state.open();
        check(state.putGeneric(MetaState::cfMeta(), strPollutedVersion, fnVersionJson(129)),
              "修复：预置被污染的 MetaState 键（错误键）");
        check(state.putGeneric(MetaState::cfMeta(), keyObject("obj-deleted"), strTombstoneJson),
              "修复：预置墓碑对象记录");
        state.close();
    }
    {
        RaftLog log(configScene, "node-1");
        log.open();
        log.setCurrentTerm(2);
        check(log.saveSnapshot(strLegacy, 3, 2), "修复：保存损坏的旧格式正文快照");
        check(log.append({{2, 4, R"({"op":"noop"})"}, {2, 5, R"({"op":"noop"})"}}),
              "修复：追加快照之后的日志条目");
        check(log.setCommitIndex(5) && log.setLastApplied(5), "修复：持久化提交/已应用边界");
        log.close();
    }
    const std::map<std::string, std::string> mapMetaBefore =
        snapshotRepairInventory(pathScene / "meta");
    const std::map<std::string, std::string> mapRaftBefore =
        snapshotRepairInventory(pathScene / "raft");

    // ---- ① dry-run：只报告，不写盘 ----
    const OfflineSnapshotRepair repairDry = repairOfflineSnapshot(configScene, false);
    check(repairDry.m_bComplete && repairDry.m_nExitCode == 2 && !repairDry.m_bHealthy,
          "修复：dry-run 检出损坏 → 完成但异常（退出码 2，未写回）");
    const sp::Json jsDryLegacy = repairDry.m_jsReport.value("legacy_snapshot", sp::Json::object());
    check(jsDryLegacy.value("source", std::string()) == "raft_body" &&
              jsDryLegacy.value("has_ufffd", false),
          "修复：dry-run 识别出 Raft 库里的损坏旧格式正文");
    check(jsDryLegacy.value("duplicate_key_texts", 0ULL) == 2ULL,
          "修复：dry-run 如实报告两处撞键（同一段被污染的键名各出现两次）");
    const sp::Json jsDryFamilies = repairDry.m_jsReport.value("key_families", sp::Json::object());
    for (const auto &tpExpect : std::vector<std::pair<std::string, uint64_t>>{
             {"object_chunk_ref", 2ULL}, {"package_version", 2ULL},
             {"annotation_episode", 1ULL}, {"annotation_review", 1ULL}}) {
        const std::string &strFamily = tpExpect.first;
        const uint64_t u64Expect = tpExpect.second;
        const sp::Json jsFamily = jsDryFamilies.value(strFamily, sp::Json::object());
        check(jsFamily.value("entries", 0ULL) == u64Expect &&
                  jsFamily.value("damaged", 0ULL) == u64Expect,
              "修复：dry-run 逐族报告条目数与损坏数（" + strFamily + "）");
        check(jsFamily.value("rebuilt", 0ULL) == u64Expect &&
                  jsFamily.value("intact", 0ULL) == 0ULL &&
                  jsFamily.value("unrebuildable", 0ULL) == 0ULL,
              "修复：dry-run 逐族报告可重建数（" + strFamily + "）");
        check(jsFamily.contains("rebuilt_key_samples") &&
                  jsFamily["rebuilt_key_samples"].is_array() &&
                  !jsFamily["rebuilt_key_samples"].empty() &&
                  jsFamily["rebuilt_key_samples"][0].contains("key_hex") &&
                  jsFamily["rebuilt_key_samples"][0].contains("key_sha256"),
              "修复：dry-run 给出被重建键的十六进制/摘要样本（" + strFamily + "）");
    }
    const sp::Json jsDryConflicts = repairDry.m_jsReport.value("conflicts", sp::Json::object());
    check(jsDryConflicts.value("by_form", sp::Json::object())
                  .value("duplicate_polluted_key_text", 0ULL) == 2ULL &&
              jsDryConflicts.value("total", 0ULL) == 2ULL,
          "修复：撞键条目被如实报告，而不是被静默丢弃");
    check(jsDryConflicts.value("blocking", 1ULL) == 0ULL,
          "修复：可由值重建的撞键不阻塞写回");
    const sp::Json jsResidual = repairDry.m_jsReport.value("residual_risk", sp::Json::object());
    check(jsResidual.value("requires_business_confirmation", false) &&
              jsResidual.value("deleted_records_may_resurrect", false) &&
              jsResidual.value("updates_since_pollution_may_be_lost", false),
          "修复：报告写明残余风险（删除/更新可能丢失、已删除的记录可能复活）并标注需业务方确认");
    const std::string strDryReport = sp::canonicalJson(repairDry.m_jsReport);
    check(strDryReport.find("pkg-1") == std::string::npos &&
              strDryReport.find("proj-1") == std::string::npos &&
              strDryReport.find("chunk-128") == std::string::npos &&
              strDryReport.find("approved") == std::string::npos,
          "修复：报告脱敏（不含业务值与标识明文，只给十六进制/摘要）");
    // 不写盘：dry-run 之后 Raft 库与 MetaState 逐字节不变。
    check(snapshotRepairInventory(pathScene / "raft") == mapRaftBefore,
          "修复：dry-run 不写盘（raft/ 逐字节不变）");
    check(snapshotRepairInventory(pathScene / "meta") == mapMetaBefore,
          "修复：dry-run 不打开/不改写 MetaState（meta/ 逐字节不变）");

    // ---- ② --apply：写回 v2，四族键数 = 完好 + 重建 ----
    const OfflineSnapshotRepair repairApply = repairOfflineSnapshot(configScene, true);
    check(repairApply.m_bComplete && repairApply.m_nExitCode == 0 && repairApply.m_bHealthy,
          "修复：--apply 写回 v2 后完成且健康（退出码 0）");
    check(repairApply.m_jsReport.value("overall", sp::Json::object())
                  .value("action", std::string()) == "repaired",
          "修复：摘要标注动作为 repaired");
    const sp::Json jsAfter = repairApply.m_jsReport.value("snapshot_after", sp::Json::object());
    check(jsAfter.value("written", false) && jsAfter.value("verified", true) &&
              jsAfter.value("bad_keys", 1ULL) == 0ULL,
          "修复：写回的 v2 正文通过复验且不含坏键");
    check(jsAfter.value("format", 0ULL) == 2ULL &&
              jsAfter.value("snapshot_index", 0ULL) == 3ULL &&
              jsAfter.value("snapshot_term", 0ULL) == 2ULL,
          "修复：v2 正文保留原快照边界（index/term 不变）");
    const sp::Json jsAfterFamilies = jsAfter.value("key_families", sp::Json::object());
    check(jsAfterFamilies.value("object_chunk_ref", 0ULL) == 2ULL &&
              jsAfterFamilies.value("package_version", 0ULL) == 2ULL &&
              jsAfterFamilies.value("annotation_episode", 0ULL) == 1ULL &&
              jsAfterFamilies.value("annotation_review", 0ULL) == 1ULL,
          "修复：写回的 v2 四族键数与【完好 + 重建】逐项一致");
    check(snapshotRepairInventory(pathScene / "meta") == mapMetaBefore,
          "修复：--apply 不写 MetaState（meta/ 逐字节不变）");
    std::string strRepairedBody;
    {
        RaftLog log(configScene, "node-1");
        log.open();
        const auto optBody = log.loadSnapshot();
        check(optBody.has_value(), "修复：Raft 库里存在修复后的正文");
        if (optBody.has_value()) {
            strRepairedBody = *optBody;
        }
        check(log.lastIndex() == 5ULL && log.commitIndex() == 5ULL &&
                  log.lastApplied() == 5ULL && log.snapshotIndex() == 3ULL &&
                  log.snapshotTerm() == 2ULL,
              "修复：写回不改动边界（快照之后的日志后缀保留，供启动重放）");
        check(log.entryAt(4).has_value() && log.entryAt(5).has_value(),
              "修复：写回保留 (snapshotIndex, commitIndex] 的日志条目");
        log.close();
    }
    bool bStrictOk = true;
    try {
        (void)sp::parseJsonStrict(strRepairedBody, "repaired_snapshot");
    } catch (const std::exception &) {
        bStrictOk = false;
    }
    check(bStrictOk, "修复：写回的 v2 正文可被严格解析（无重复键、合法 UTF-8）");
    {
        // 恢复：四族键逐项读回；墓碑逐字节不变（绝不重建/复活被删除的记录）。
        const fs::path pathRestore = pathRoot / "repair-snapshot-restore";
        fs::remove_all(pathRestore);
        MetaState restored(makeEngineConfig(pathRestore), "node-2");
        restored.open();
        check(restored.restoreSnapshotJson(strRepairedBody),
              "修复：v2 正文可被 restoreSnapshotJson 恢复");
        check(restored.getGeneric(MetaState::cfMeta(), keyPackageVersion("pkg-1", 128)).has_value() &&
                  restored.getGeneric(MetaState::cfMeta(), keyPackageVersion("pkg-1", 129)).has_value(),
              "修复：版本 128 与 129 的原键都被重建（撞键不再折叠）");
        check(restored.getGeneric(MetaState::cfMeta(), keyObjectChunk("obj-1", 128)).has_value() &&
                  restored.getGeneric(MetaState::cfMeta(), keyObjectChunk("obj-1", 129)).has_value(),
              "修复：块序号 128 与 129 的原键都被重建");
        check(restored.getGeneric(MetaState::cfMeta(),
                                  keyAnnotationEpisode("proj-1", "pkg-1", 130)).has_value(),
              "修复：episode 原键被重建");
        check(restored.getGeneric(MetaState::cfMeta(),
                                  keyAnnotationReview("proj-1", "pkg-1", 130, 131)).has_value(),
              "修复：review 原键被重建");
        const auto optTombstone = restored.getGeneric(MetaState::cfMeta(), keyObject("obj-deleted"));
        check(optTombstone.has_value() && *optTombstone == strTombstoneJson,
              "修复：墓碑记录逐字节不变（不改成 COMMITTED、不复活已删除的记录）");
        const sp::Json jsInspect = sp::parseJsonStrict(restored.inspectStateReport(), "inspect");
        check(jsInspect.value("status", std::string()) == "healthy",
              "修复：恢复后的键空间被只读检测判为健康（坏键归零）");
        restored.close();
    }

    // ---- 现场 B：值被写错（重建出的键与键里幸存的字节矛盾）→ 冲突如实报告且拒绝写回 ----
    const fs::path pathConflict = pathRoot / "repair-snapshot-conflict";
    fs::remove_all(pathConflict);
    const sp::Config configConflict = makeEngineConfig(pathConflict);
    std::vector<std::pair<std::string, std::string>> vConflictEntries;
    // 键是块序号 200（0xC8 被替换），值却说 index=5：重建出的键与幸存字节不一致。
    vConflictEntries.emplace_back(keyObjectChunk("obj-1", 200), fnChunkJson(5));
    const std::string strConflictBody = legacySnapshotBody(vConflictEntries, 3, 2);
    {
        MetaState state(configConflict, "node-1");
        state.open();
        state.close();
    }
    {
        RaftLog log(configConflict, "node-1");
        log.open();
        check(log.saveSnapshot(strConflictBody, 1, 2), "修复：冲突现场保存旧格式正文");
        check(log.setCommitIndex(1) && log.setLastApplied(1), "修复：冲突现场持久化边界");
        log.close();
    }
    const OfflineSnapshotRepair repairConflict = repairOfflineSnapshot(configConflict, true);
    check(repairConflict.m_bComplete && repairConflict.m_nExitCode == 2 && !repairConflict.m_bHealthy,
          "修复：键与值不一致 → 完成但异常（退出码 2，拒绝写回）");
    check(repairConflict.m_jsReport.value("conflicts", sp::Json::object())
                  .value("by_form", sp::Json::object())
                  .value("key_value_inconsistent", 0ULL) == 1ULL,
          "修复：键与值不一致的条目被如实报告为冲突（不静默丢弃）");
    check(repairConflict.m_jsReport.value("conflicts", sp::Json::object()).value("blocking", 0ULL) == 1ULL,
          "修复：键与值不一致是阻塞冲突");
    // 有阻塞冲突时在组装之前就返回：连【新快照】分项都不该有（written=false 不够强，
    // 那可能是"组装了但没写"；这里要求根本没组装）。
    check(repairConflict.m_jsReport.value("snapshot_after", sp::Json::object()).empty(),
          "修复：有阻塞冲突时不组装也不写回 v2 正文");
    {
        RaftLog log(configConflict, "node-1");
        log.open();
        const auto optBody = log.loadSnapshot();
        check(optBody.has_value() && *optBody == strConflictBody,
              "修复：拒绝后现场正文逐字节不变");
        log.close();
    }

    // ---- 现场 C：含 U+FFFD 的键不属于四个数值键族 → 拒绝修复（设计「通用规则」）----
    const fs::path pathOutside = pathRoot / "repair-snapshot-outside";
    fs::remove_all(pathOutside);
    const sp::Config configOutside = makeEngineConfig(pathOutside);
    std::string strOutsideKey = keyTask("t-1");
    strOutsideKey.replace(strOutsideKey.size() - 1, 1, "\xEF\xBF\xBD");
    std::vector<std::pair<std::string, std::string>> vOutsideEntries;
    vOutsideEntries.emplace_back(strOutsideKey, sp::dumpJson({{"task_id", "t-1"}}));
    const std::string strOutsideBody = legacySnapshotBody(vOutsideEntries, 2, 2);
    {
        MetaState state(configOutside, "node-1");
        state.open();
        state.close();
    }
    {
        RaftLog log(configOutside, "node-1");
        log.open();
        check(log.saveSnapshot(strOutsideBody, 1, 2), "修复：非数值键族现场保存旧格式正文");
        check(log.setCommitIndex(1) && log.setLastApplied(1), "修复：非数值键族现场持久化边界");
        log.close();
    }
    const OfflineSnapshotRepair repairOutside = repairOfflineSnapshot(configOutside, true);
    check(repairOutside.m_bComplete && repairOutside.m_nExitCode == 2,
          "修复：损坏键不属于四个数值键族 → 完成但异常（退出码 2）");
    check(repairOutside.m_jsReport.value("conflicts", sp::Json::object())
                  .value("by_form", sp::Json::object())
                  .value("damaged_key_outside_families", 0ULL) == 1ULL,
          "修复：不属于四个数值键族的损坏键被如实报告并拒绝修复");
    {
        RaftLog log(configOutside, "node-1");
        log.open();
        const auto optBody = log.loadSnapshot();
        check(optBody.has_value() && *optBody == strOutsideBody,
              "修复：非数值键族现场被拒绝后正文逐字节不变");
        log.close();
    }

    // ---- 现场 D：旧格式但无损 / 已是 v2 → 无需修复（退出码 0，不写盘）----
    const fs::path pathClean = pathRoot / "repair-snapshot-clean";
    fs::remove_all(pathClean);
    const sp::Config configClean = makeEngineConfig(pathClean);
    std::vector<std::pair<std::string, std::string>> vCleanEntries;
    vCleanEntries.emplace_back(keyPackageVersion("pkg-1", 1), fnVersionJson(1));
    const std::string strCleanBody = legacySnapshotBody(vCleanEntries, 1, 1);
    {
        MetaState state(configClean, "node-1");
        state.open();
        state.close();
    }
    {
        RaftLog log(configClean, "node-1");
        log.open();
        check(log.saveSnapshot(strCleanBody, 1, 1), "修复：无损旧格式现场保存正文");
        check(log.setCommitIndex(1) && log.setLastApplied(1), "修复：无损旧格式现场持久化边界");
        log.close();
    }
    const OfflineSnapshotRepair repairClean = repairOfflineSnapshot(configClean, true);
    check(repairClean.m_bComplete && repairClean.m_nExitCode == 0 && repairClean.m_bHealthy,
          "修复：旧格式但无损 → 无需修复（退出码 0）");
    check(repairClean.m_jsReport.value("snapshot_after", sp::Json::object())
                  .value("reason", std::string()) == "legacy_intact" &&
              !repairClean.m_jsReport.value("snapshot_after", sp::Json::object())
                   .value("written", true),
          "修复：无损现场不写盘（当前二进制可正常恢复，下一次快照自然转 v2）");

    const fs::path pathV2 = pathRoot / "repair-snapshot-v2";
    fs::remove_all(pathV2);
    const sp::Config configV2 = makeEngineConfig(pathV2);
    std::string strV2Body;
    {
        MetaState state(configV2, "node-1");
        state.open();
        check(state.putPackageVersion("pkg-1", 128, fnVersionJson(128)), "修复：v2 现场写入版本键");
        strV2Body = state.snapshotJson();
        state.close();
    }
    {
        RaftLog log(configV2, "node-1");
        log.open();
        check(log.saveSnapshot(strV2Body, 1, 1), "修复：v2 现场保存 v2 正文");
        check(log.setCommitIndex(1) && log.setLastApplied(1), "修复：v2 现场持久化边界");
        log.close();
    }
    const OfflineSnapshotRepair repairV2 = repairOfflineSnapshot(configV2, true);
    check(repairV2.m_bComplete && repairV2.m_nExitCode == 0 && repairV2.m_bHealthy &&
              repairV2.m_jsReport.value("snapshot_after", sp::Json::object())
                      .value("reason", std::string()) == "already_v2",
          "修复：已是 v2 正文 → 无需修复（退出码 0，不写盘）");

    // ---- 现场 E：缺数据目录 / meta / raft → 未完成且不创建任何文件；持锁时拒绝 ----
    const fs::path pathAbsent = pathRoot / "repair-snapshot-absent";
    fs::remove_all(pathAbsent);
    const OfflineSnapshotRepair repairAbsent =
        repairOfflineSnapshot(makeEngineConfig(pathAbsent), true);
    check(repairAbsent.m_nExitCode == 1 && !repairAbsent.m_bComplete,
          "修复：数据目录不存在 → 未完成（退出码 1）");
    check(!fs::exists(pathAbsent), "修复：数据目录不存在时不创建任何目录");

    const fs::path pathNoMeta = pathRoot / "repair-snapshot-nometa";
    fs::remove_all(pathNoMeta);
    fs::create_directories(pathNoMeta);
    const OfflineSnapshotRepair repairNoMeta =
        repairOfflineSnapshot(makeEngineConfig(pathNoMeta), true);
    check(repairNoMeta.m_nExitCode == 1, "修复：缺元数据库 → 未完成（退出码 1）");
    check(fs::is_empty(pathNoMeta), "修复：缺元数据库时现场仍为空目录（连实例锁都不建）");

    const fs::path pathNoRaft = pathRoot / "repair-snapshot-noraft";
    fs::remove_all(pathNoRaft);
    {
        MetaState state(makeEngineConfig(pathNoRaft), "node-1");
        state.open();
        check(state.putPackageVersion("pkg-1", 128, fnVersionJson(128)),
              "修复：缺 raft 现场写入版本键");
        state.close();
    }
    const OfflineSnapshotRepair repairNoRaft =
        repairOfflineSnapshot(makeEngineConfig(pathNoRaft), true);
    check(repairNoRaft.m_nExitCode == 1, "修复：缺 Raft 库 → 未完成（退出码 1）");
    check(!fs::exists(pathNoRaft / "instance.lock"),
          "修复：缺 Raft 库时不取实例锁（判定先于任何写入）");

    const fs::path pathLocked = pathRoot / "repair-snapshot-locked";
    fs::remove_all(pathLocked);
    const sp::Config configLocked = makeEngineConfig(pathLocked);
    {
        MetaState state(configLocked, "node-1");
        state.open();
        state.close();
    }
    {
        RaftLog log(configLocked, "node-1");
        log.open();
        check(log.saveSnapshot(strLegacy, 3, 2), "修复：持锁现场保存损坏正文");
        check(log.append({{2, 4, R"({"op":"noop"})"}}), "修复：持锁现场追加快照之后的日志");
        check(log.setCommitIndex(4) && log.setLastApplied(3), "修复：持锁现场持久化边界");
        log.close();
    }
    const std::map<std::string, std::string> mapLockedBefore =
        snapshotRepairInventory(pathLocked / "raft");
    {
        // 服务运行中：同一把实例锁被持有 → 拒绝，且现场逐字节不变。
        sp::InstanceLock lockHeld(pathLocked / "instance.lock");
        const OfflineSnapshotRepair repairLocked = repairOfflineSnapshot(configLocked, true);
        check(repairLocked.m_nExitCode == 1 && !repairLocked.m_bComplete,
              "修复：服务持锁时拒绝（退出码 1）");
        check(repairLocked.m_strError.find("实例锁") != std::string::npos,
              "修复：拒绝理由取自实例锁判定（先于任何写入）");
        check(snapshotRepairInventory(pathLocked / "raft") == mapLockedBefore,
              "修复：持锁拒绝时现场逐字节不变");
    }
}

int runEngineRepairUnitTests(const fs::path &pathRoot) {
    // 「存量数据处置」情况 A/B：从完好的 MetaState 重新导出快照（离线重建）。
    testRebuildSnapshotOffline(pathRoot);
    // 「存量数据处置」情况 D：从**已损坏的快照文本**重建四个数值键族的键。
    testRepairSnapshotOffline(pathRoot);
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
    return runEngineRepairUnitTests(pathRoot) == 0 ? 0 : 1;
}
