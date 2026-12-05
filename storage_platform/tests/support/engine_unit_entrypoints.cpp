// 引擎单测的进程级入口实现（P0-6 纯机械搬移，函数体逐字未改）。
// 单独成一个编译单元：storage-unit（python 集成用例的现场预置器）与各引擎域测试目标
// 共用同一份实现，避免每个目标重复编译 fixture 头。
#include "engine_unit_entrypoints.h"

#include "engine_unit_support.h"
#include "engine_unit_fixtures.h"
#include "engine_unit_offline_fixtures.h"

// 测试专用：把"升级前"的旧键布局预置到任意 STORAGE_ROOT，供 python 集成用例
// （python/tests/test_project_keyspace_migration.py）在启动新二进制前构造现场。
// 生产二进制没有任何写旧键的路径，因此只能由测试二进制代劳。
// 触发方式：SP_TEST_SEED_LEGACY_PROJECTS="<id>:<name>[,<id>:<name>...]"，目标根目录取自
// SP_TEST_SEED_LEGACY_ROOT（**不是** STORAGE_ROOT：本二进制前面的 testConfig 会把
// STORAGE_ROOT 覆写成 /tmp/sp-unit）。
// 返回是否已执行（true 表示 main 应直接退出、不跑单测）。
bool seedLegacyProjectsForTest() {
    using namespace sp::engine;
    const char *szSeed = std::getenv("SP_TEST_SEED_LEGACY_PROJECTS");
    if (szSeed == nullptr || *szSeed == '\0') {
        return false;
    }
    std::string strRoot;
    if (const char *szRoot = std::getenv("SP_TEST_SEED_LEGACY_ROOT")) {
        strRoot = szRoot;
    }
    if (strRoot.empty()) {
        std::cout << "FAIL[engine]: 预置旧键布局需要 SP_TEST_SEED_LEGACY_ROOT\n";
        return true;
    }
    sp::Config config;
    config.m_pathRoot = strRoot;
    MetaState state(config, "seed");
    state.open();
    std::string strRemaining(szSeed);
    size_t nPos = 0;
    while (nPos <= strRemaining.size()) {
        const size_t nComma = strRemaining.find(',', nPos);
        const std::string strEntry = strRemaining.substr(
            nPos, nComma == std::string::npos ? std::string::npos : nComma - nPos);
        if (!strEntry.empty()) {
            const size_t nColon = strEntry.find(':');
            const std::string strId = strEntry.substr(0, nColon);
            const std::string strName =
                nColon == std::string::npos ? strId : strEntry.substr(nColon + 1);
            const std::string strJson =
                sp::dumpJson({{"project_id", strId}, {"project_name", strName}});
            state.putGeneric(MetaState::cfMeta(), keyPackageMeta(strId), strJson);
            std::cout << "seeded: " << strId << "\n";
        }
        if (nComma == std::string::npos) {
            break;
        }
        nPos = nComma + 1;
    }
    state.close();
    return true;
}

// 测试专用：把"情况 D"（存量数据处置的最后手段）现场预置到任意 STORAGE_ROOT，供
// python 集成用例（python/tests/test_repair_snapshot.py）在启动修复工具前构造现场。
// 生产二进制没有任何写**旧格式**快照的路径（v2 一律 base64），因此只能由测试二进制代劳。
// 触发方式：SP_TEST_SEED_REPAIR_SNAPSHOT="<project_id>"，目标根目录取自
// SP_TEST_SEED_REPAIR_ROOT（**不是** STORAGE_ROOT：本二进制前面的 testConfig 会把
// STORAGE_ROOT 覆写成 /tmp/sp-unit）。返回是否已执行（true 表示 main 应直接退出）。
//
// 现场形态（情况 D）：MetaState 已被污染（错误键 + 多出来的记录），Raft 库里是**损坏的
// 旧格式正文**（版本 128/129 与块序号 128/129 撞键、episode/review 各一条）+ 快照之后的
// noop 日志（启动要重放），提交/已应用边界在快照之后。
bool seedRepairSnapshotForTest() {
    using namespace sp::engine;
    const char *szSeed = std::getenv("SP_TEST_SEED_REPAIR_SNAPSHOT");
    if (szSeed == nullptr || *szSeed == '\0') {
        return false;
    }
    std::string strRoot;
    if (const char *szRoot = std::getenv("SP_TEST_SEED_REPAIR_ROOT")) {
        strRoot = szRoot;
    }
    if (strRoot.empty()) {
        std::cout << "FAIL[engine]: 预置损坏快照需要 SP_TEST_SEED_REPAIR_ROOT\n";
        return true;
    }
    const std::string strProjectId(szSeed);
    sp::Config config;
    config.m_pathRoot = strRoot;
    const auto fnVersionJson = [](uint64_t u64Version) {
        return sp::dumpJson({{"package_id", "pkg-seed"},
                             {"version", u64Version},
                             {"state", u64Version == 129 ? "PUBLISHED" : "DRAFT"}});
    };
    const auto fnChunkJson = [](uint32_t u32Index) {
        return sp::dumpJson({{"index", u32Index},
                             {"chunk_id", "chunk-" + std::to_string(u32Index)},
                             {"length", 1024}});
    };
    const std::string strEpisodeJson = sp::dumpJson({{"project_id", strProjectId},
                                                     {"package_id", "pkg-seed"},
                                                     {"episode_index", 130},
                                                     {"published_version", 129}});
    const std::string strReviewJson = sp::dumpJson({{"project_id", strProjectId},
                                                    {"package_id", "pkg-seed"},
                                                    {"episode_index", 130},
                                                    {"review_seq", 131},
                                                    {"verdict", "approved"}});
    std::vector<std::pair<std::string, std::string>> vEntries;
    vEntries.emplace_back(keyPackageVersion("pkg-seed", 128), fnVersionJson(128));
    vEntries.emplace_back(keyPackageVersion("pkg-seed", 129), fnVersionJson(129));
    vEntries.emplace_back(keyObjectChunk("obj-seed", 128), fnChunkJson(128));
    vEntries.emplace_back(keyObjectChunk("obj-seed", 129), fnChunkJson(129));
    vEntries.emplace_back(keyAnnotationEpisode(strProjectId, "pkg-seed", 130), strEpisodeJson);
    vEntries.emplace_back(keyAnnotationReview(strProjectId, "pkg-seed", 130, 131), strReviewJson);
    // 未被缺陷影响的普通记录（项目记录）：修复 + 恢复 + 重放之后必须仍读得到。
    vEntries.emplace_back(keyProject(strProjectId),
                          sp::dumpJson({{"project_id", strProjectId},
                                        {"project_name", "情况D演示项目"}}));
    const std::string strLegacy = legacySnapshotBody(vEntries, 5, 2);
    {
        // 被污染的 MetaState：曾成功恢复过损坏快照的节点就长这样（错误键 + 多一条记录）。
        MetaState state(config, "seed");
        state.open();
        const std::string strPolluted = polluteKeyBytes(keyPackageVersion("pkg-seed", 128));
        state.putGeneric(MetaState::cfMeta(), strPolluted, fnVersionJson(128));
        state.putGeneric(MetaState::cfMeta(),
                         polluteKeyBytes(keyPackageVersion("pkg-seed", 130)),
                         fnVersionJson(130));
        state.close();
    }
    {
        RaftLog log(config, "seed");
        log.open();
        log.setCurrentTerm(2);
        if (!log.saveSnapshot(strLegacy, 3, 2)) {
            std::cout << "FAIL[engine]: 预置损坏快照正文失败\n";
            log.close();
            return true;
        }
        if (!log.append({{2, 4, R"({"op":"noop"})"}, {2, 5, R"({"op":"noop"})"}})) {
            std::cout << "FAIL[engine]: 预置快照之后的日志失败\n";
            log.close();
            return true;
        }
        log.setCommitIndex(5);
        log.setLastApplied(5);
        log.close();
    }
    std::cout << "seeded: " << strProjectId << "\n";
    // 期望的四族计数：修好之后 restore 出来的键空间必须逐项对得上（python 用例据此断言）。
    std::cout << "seeded_families: "
              << sp::canonicalJson({{"object_chunk_ref", 2},
                                    {"package_version", 2},
                                    {"annotation_episode", 1},
                                    {"annotation_review", 1}})
              << "\n";
    return true;
}

// B5-6.1-07（决策设计 D1）历史兼容的 python 端到端现场预置：把"升级前旧节点写下的
// 非法清单"预置到任意 STORAGE_ROOT，供 python/tests/test_manifest_path_contract.py 在
// 启动服务前后核对"读取/旧日志重放/快照恢复不被追溯拒绝"。
// 生产二进制没有任何写非法清单的路径（新入口一律拒绝），只能由测试二进制代劳。
// 触发方式：SP_TEST_SEED_LEGACY_MANIFEST="<project_id>:<package_id>"，目标根目录取自
// SP_TEST_SEED_LEGACY_MANIFEST_ROOT（**不是** STORAGE_ROOT：本二进制前面的 testConfig
// 会把 STORAGE_ROOT 覆写成 /tmp/sp-unit）。
//
// 现场同时覆盖两条历史路径：
//   - **旧日志重放**：put_package_meta + put_package_version 两条命令写进 Raft 日志，
//     启动时从 index 0 起重放（无快照）；
//   - **快照恢复**：另一条含**不同**非法路径的版本记录写进 MetaState 并导出 v2 快照
//     正文，快照边界之后的日志只有 noop，启动时先 restore 再重放剩余条目。
// 两条非法路径的形态都被入口校验拒绝（raw/../x 走 .. 规则、C:\x 走冒号/反斜杠规则），
// 因此本预置**不可能**经新入口产生——它只代表升级前的存量。
bool seedLegacyManifestForTest() {
    using namespace sp::engine;
    const char *szSeed = std::getenv("SP_TEST_SEED_LEGACY_MANIFEST");
    if (szSeed == nullptr || *szSeed == '\0') {
        return false;
    }
    std::string strRoot;
    if (const char *szRoot = std::getenv("SP_TEST_SEED_LEGACY_MANIFEST_ROOT")) {
        strRoot = szRoot;
    }
    if (strRoot.empty()) {
        std::cout << "FAIL[engine]: 预置历史非法清单需要 SP_TEST_SEED_LEGACY_MANIFEST_ROOT\n";
        return true;
    }
    const std::string strSeed(szSeed);
    const size_t nColon = strSeed.find(':');
    if (nColon == std::string::npos) {
        std::cout << "FAIL[engine]: SP_TEST_SEED_LEGACY_MANIFEST 需要 <project_id>:<package_id>\n";
        return true;
    }
    const std::string strProjectId = strSeed.substr(0, nColon);
    const std::string strPackageId = strSeed.substr(nColon + 1);
    // 新入口会拒绝的旧非法路径：日志那条走 .. 规则，快照那条走冒号/反斜杠规则。
    const std::string strLogPath = "raw/../legacy-log.bin";
    const std::string strSnapshotPath = "raw" "\\" "legacy:snapshot.bin";
    // 旧日志里还有一条**草稿**版本，用来验证"对既有非法清单重新 PUT 按新规则被拒绝"
    // （D1：重新 PUT 按新规则校验，含修改已有草稿）。它与 strLogPath 不同，避免把
    // "路径值"与"版本状态"两件事混在一条记录上。
    const std::string strDraftPath = "raw/./legacy-draft.bin";
    const std::string strCreatedAt = "2026-01-01T00:00:00Z";
    const std::string strPackageJson = sp::dumpJson({{"package_id", strPackageId},
                                                     {"project_id", strProjectId},
                                                     {"next_version", 3},
                                                     {"latest_version", 1},
                                                     {"created_at", strCreatedAt}});
    const auto fnVersionJson = [&](uint64_t u64Version, const std::string &strPath,
                                   const std::string &strState) {
        return sp::dumpJson(
            {{"package_id", strPackageId},
             {"version", u64Version},
             {"state", strState},
             {"expected_parent_version", 0},
             {"latest_version", 1},
             {"note", ""},
             {"source", nullptr},
             {"created_at", strCreatedAt},
             {"published_at", strState == "PUBLISHED" ? sp::Json(strCreatedAt) : sp::Json(nullptr)},
             {"deleted_at", nullptr},
             {"manifest_digest", sp::sha256Hex(strPath)},
             {"manifest",
              {{"metadata", {{"device", "d-legacy"}}},
               {"entries", sp::Json::array({{{"path", strPath},
                                             {"role", "raw"},
                                             {"blob_id", "legacy-blob"}}})}}}});
    };
    sp::Config config;
    config.m_pathRoot = strRoot;
    // ① 旧日志重放现场：两条命令写进日志，无快照，启动后从 index 0 重放。
    {
        // 项目记录同样带 project_name：读路径按包记录的 project_id 校验归属。
        MetaState state(config, "seed");
        state.open();
        state.putProject(strProjectId, sp::dumpJson({{"project_id", strProjectId},
                                                     {"project_name", "历史兼容演示项目"}}));
        state.close();
    }
    // ①b G1 存量审计现场：主根目录里再放四条**升级前写入**的版本记录，覆盖 D1 的
    // 三类判据（合法、完全重复、文件/后代前缀冲突）与一条非法单路径。它们走状态机直写，
    // 与"新入口"无关；审计只统计、不修复、不因存量非法而失败。
    {
        MetaState state(config, "seed");
        state.open();
        const auto fnRecord = [&](uint64_t u64Version, const std::string &strState,
                                  const sp::Json &jsEntries) {
            return sp::dumpJson(
                {{"package_id", strPackageId},
                 {"version", u64Version},
                 {"state", strState},
                 {"expected_parent_version", 0},
                 {"latest_version", 1},
                 {"note", ""},
                 {"source", nullptr},
                 {"created_at", strCreatedAt},
                 {"published_at", nullptr},
                 {"deleted_at", nullptr},
                 {"manifest_digest", sp::sha256Hex(sp::canonicalJson(jsEntries))},
                 {"manifest", {{"metadata", {{"device", "d-legacy"}}}, {"entries", jsEntries}}}});
        };
        const auto fnEntries = [](const std::vector<std::string> &vPaths) {
            sp::Json jsOut = sp::Json::array();
            for (const std::string &strPath : vPaths) {
                jsOut.push_back({{"path", strPath}, {"role", "raw"}, {"blob_id", "legacy-blob"}});
            }
            return jsOut;
        };
        // 合法：不参与任何问题计数。
        state.putPackageVersion(strPackageId, 3,
                                fnRecord(3, "DRAFT", fnEntries({"raw/ok-a.bin", "raw/ok-b.bin"})));
        // 非法单路径（点段）。
        state.putPackageVersion(strPackageId, 4,
                                fnRecord(4, "DRAFT", fnEntries({"raw/./bad.bin"})));
        // 完全重复：同一路径出现两次。
        state.putPackageVersion(
            strPackageId, 5,
            fnRecord(5, "DRAFT", fnEntries({"raw/dup.bin", "raw/dup.bin"})));
        // 非相邻前缀冲突：a 与 a/c 被 a-b 隔开。
        state.putPackageVersion(
            strPackageId, 6,
            fnRecord(6, "DRAFT", fnEntries({"a", "a-b", "a/c"})));
        state.close();
    }
    {
        RaftLog log(config, "seed");
        log.open();
        log.setCurrentTerm(1);
        if (!log.append({{1, 1, cmd::encodePutPackageMeta(strPackageId, strPackageJson)},
                         {1, 2, cmd::encodePutPackageVersion(
                                    strPackageId, 1,
                                    fnVersionJson(1, strLogPath, "PUBLISHED"))},
                         {1, 3, cmd::encodePutPackageVersion(
                                    strPackageId, 2,
                                    fnVersionJson(2, strDraftPath, "DRAFT"))}})) {
            std::cout << "FAIL[engine]: 预置旧日志失败\n";
            log.close();
            return true;
        }
        if (!log.setCommitIndex(3) || !log.setLastApplied(0)) {
            std::cout << "FAIL[engine]: 预置日志边界失败\n";
            log.close();
            return true;
        }
        log.close();
    }
    // ② 快照恢复现场：独立根目录，快照内含另一条旧非法路径，边界之后只有 noop。
    {
        const std::string strSnapRoot = strRoot + "/snapshot-root";
        sp::Config configSnap;
        configSnap.m_pathRoot = strSnapRoot;
        std::string strSnapshotBody;
        {
            MetaState state(configSnap, "seed");
            state.open();
            // 项目归属：读路径按 package/<id>/meta 里的 project_id 校验归属，因此预置现场
            // 必须自带该项目记录（形态与 bootstrap-project 写下的一致）。
            state.putProject(strProjectId,
                             sp::dumpJson({{"project_id", strProjectId},
                                           {"project_name", "历史兼容演示项目"}}));
            state.putPackageMeta(strPackageId, strPackageJson);
            // 快照现场两条记录：版本 1 已发布（含反斜杠 + 冒号的旧非法路径）、
            // 版本 2 草稿（合法路径）。恢复后读路径必须原样读出这两条。
            state.putPackageVersion(strPackageId, 1,
                                    fnVersionJson(1, strSnapshotPath, "PUBLISHED"));
            state.putPackageVersion(strPackageId, 2,
                                    fnVersionJson(2, "raw/legacy-draft.bin", "DRAFT"));
            strSnapshotBody = state.snapshotJson();
            state.close();
        }
        RaftLog log(configSnap, "seed");
        log.open();
        log.setCurrentTerm(2);
        if (!log.saveSnapshot(strSnapshotBody, 2, 1) ||
            !log.append({{2, 3, R"({"op":"noop"})"}})) {
            std::cout << "FAIL[engine]: 预置历史快照失败\n";
            log.close();
            return true;
        }
        if (!log.setCommitIndex(3) || !log.setLastApplied(2)) {
            std::cout << "FAIL[engine]: 预置快照边界失败\n";
            log.close();
            return true;
        }
        log.close();
    }
    std::cout << "seeded_manifest: " << strProjectId << ":" << strPackageId << "\n";
    return true;
}

// 子进程入口（B5-6.5-02）：构造引擎、启动，然后直接走 ticker 的 fail-stop
// 路径（与 ticker 线程 catch 块调用的同一函数），进程应以 EXIT_FAILURE 终止。
int runEngineUnitTickerFailStopChild(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot);
    // 生产里 main 会先按配置安装日志（stderr 或文件）；单元测试进程默认没有安装过，
    // 因此这里显式安装 stderr，才能验证 "engine.ticker_fatal 可定位"。
    sp::logConfigure("", "", sp::LogLevel::kInfo);
    sp::Config config;
    config.m_pathRoot = pathRoot;
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    if (!engine.start()) {
        std::cerr << "child: engine start failed" << std::endl;
        return 3;
    }
    triggerTickerFailStopForTest(engine, "std::exception: injected ticker fault");
    std::cerr << "child: fail-stop 未生效（不应到达此处）" << std::endl;
    return 4;
}
