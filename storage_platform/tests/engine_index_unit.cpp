// 包/转换二级索引、分页、自愈与项目键空间迁移（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// 3.2 项目记录与数据包记录共用 package/<id>/meta。用项目 ID 当 package_id 创建版本
// 必须返回 404 且项目记录一字未改。
// 判别性：撤销 package_id 相等校验后，本用例两处断言失败（创建成功 + 项目记录被覆盖）。
void testProjectIdCannotBeUsedAsPackageId(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "proj-as-pkg");
    DistributedEngine engine(makeEngineConfig(pathRoot / "proj-as-pkg"));
    check(engine.start(), "项目 ID 当包 ID：引擎启动");
    const std::string strProjectId = "0123456789abcdef0123456789abcdef";

    // 模拟 bootstrap：项目记录写进 package/<project_id>/meta，JSON 里只有
    // project_id/project_name（没有 package_id）。
    const sp::Json jsProject = {{"project_id", strProjectId}, {"project_name", "演示项目"}};
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(strProjectId, sp::dumpJson(jsProject)));
    const auto optBefore = packageMetaRawForTest(engine, strProjectId);
    check(optBefore.has_value() && *optBefore == sp::dumpJson(jsProject),
          "项目 ID 当包 ID：项目记录已就位");

    // 持写令牌的用户对自己的 project_id 创建版本：必须 404。
    const auto resVersion = engine.createVersion(strProjectId, strProjectId, "proj-as-pkg-key", 0,
                                                  std::nullopt, "note");
    check(resVersion.m_nStatus == 404, "项目 ID 当包 ID：创建版本返回 404（不覆盖项目记录）");
    const auto optAfter = packageMetaRawForTest(engine, strProjectId);
    check(optAfter.has_value() && *optAfter == sp::dumpJson(jsProject),
          "项目 ID 当包 ID：项目记录一字未改（project_name 未丢失）");
    // getVersion 同样按 not_found 处理。
    check(engine.getVersion(strProjectId, strProjectId, 1).m_nStatus == 404,
          "项目 ID 当包 ID：读取版本返回 404");
    // 列表不应把项目记录当成一个无 ID 的包返回。
    const auto resList = engine.listPackages(strProjectId, PackageQuery());
    check(resList.m_nStatus == 200 &&
              resList.m_jsBody.value("items", sp::Json::array()).empty(),
          "项目 ID 当包 ID：包列表不返回项目记录");
    engine.stop();
}

// 「项目记录与包记录的键空间分离」：迁移（新键写入、旧键删除、包记录原样、
// 幂等零重复写）、双读回退、快照交互与 inspect-state 报告。
//
// 判别性：
//   - 迁移函数缺失          → "新键已写入"断言失败；
//   - 写成无条件搬移 package/ 全部键 → "包记录原键原值不动"断言失败（包记录会消失）；
//   - 去掉旧键回退          → "只有旧键时仍能读到项目名"断言失败；
//   - 迁移判据误把包记录算项目 → 搬迁条数断言失败。
void testProjectKeyspaceMigration(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProjectId = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const std::string strPkgA = "11111111111111111111111111111111";
    const std::string strPkgB = "22222222222222222222222222222222";
    const std::string strProjectJson = sp::dumpJson(
        {{"project_id", strProjectId}, {"project_name", "演示项目"}});
    const std::string strPkgAJson = sp::dumpJson(
        {{"package_id", strPkgA},
         {"project_id", strProjectId},
         {"next_version", 3},
         {"latest_version", 2},
         {"created_at", "2026-01-01T00:00:00Z"}});
    const std::string strPkgBJson = sp::dumpJson(
        {{"package_id", strPkgB},
         {"project_id", strProjectId},
         {"next_version", 1},
         {"latest_version", 0},
         {"created_at", "2026-01-02T00:00:00Z"}});

    const fs::path pathData = pathRoot / "project-keyspace";
    fs::remove_all(pathData);
    {
        // 升级现场：1 条项目记录在旧键 package/<pid>/meta，另有 2 条数据包记录。
        MetaState state(makeEngineConfig(pathData), "node-1");
        state.open();
        check(state.putGeneric(MetaState::cfMeta(), keyPackageMeta(strProjectId), strProjectJson),
              "键空间：项目记录已写入旧键 package/<pid>/meta");
        state.putPackageMeta(strPkgA, strPkgAJson);
        state.putPackageMeta(strPkgB, strPkgBJson);
        check(state.listProjects().empty(), "键空间：迁移前 project/ 键族为空");
        check(MetaState::isProjectRecordJson(strProjectJson), "键空间：项目记录判据为真");
        check(!MetaState::isProjectRecordJson(strPkgAJson), "键空间：包记录判据为假");
        const sp::Json jsInspectBefore = sp::parseJsonStrict(state.inspectStateReport(), "inspect");
        check(jsInspectBefore.value("legacy_project_records", 0ULL) == 1,
              "键空间：inspect 报告残留旧键项目记录数=1");

        const auto migration = state.migrateProjectKeys(false);
        check(migration.m_bOk, "键空间：迁移成功");
        check(migration.m_u64Migrated == 1, "键空间：恰好搬迁 1 条项目记录");
        check(migration.m_vProjectIds.size() == 1 && migration.m_vProjectIds[0] == strProjectId,
              "键空间：搬迁清单含该 project_id");

        // 新键存在且值不变（只挪键不改值）。
        const auto optNew = state.getProject(strProjectId);
        check(optNew.has_value() && *optNew == strProjectJson, "键空间：新键 project/<pid> 已写入");
        // 旧键已删。
        check(!state.getPackageMeta(strProjectId).has_value(), "键空间：旧键 package/<pid>/meta 已删");
        // 包记录原键原值不动（判别性：无条件搬移会在这里失败）。
        check(state.getPackageMeta(strPkgA) == std::optional<std::string>(strPkgAJson),
              "键空间：包记录 A 原键原值不动");
        check(state.getPackageMeta(strPkgB) == std::optional<std::string>(strPkgBJson),
              "键空间：包记录 B 原键原值不动");
        check(!state.getProject(strPkgA).has_value() && !state.getProject(strPkgB).has_value(),
              "键空间：包记录未被误搬进 project/ 键族");

        // 第二遍：旧键已不存在、扫描为空、零写入（幂等）。
        const auto second = state.migrateProjectKeys(false);
        check(second.m_bOk && second.m_u64Migrated == 0 && second.m_vProjectIds.empty(),
              "键空间：第二遍零写入（幂等）");

        const sp::Json jsInspectAfter = sp::parseJsonStrict(state.inspectStateReport(), "inspect");
        check(jsInspectAfter.value("legacy_project_records", 0ULL) == 0,
              "键空间：迁移后 inspect 报告残留旧键数=0");
        check(jsInspectAfter.value("meta_keys", sp::Json::object())
                  .value("project", sp::Json::object())
                  .value("keys", 0ULL) == 1,
              "键空间：inspect 报告 project/ 族计数=1");

        // 迁移完成的节点导出快照；新节点恢复后 project/ 键必须存在。
        MetaState restored(makeEngineConfig(pathRoot / "project-keyspace-restore"), "node-2");
        restored.open();
        check(restored.restoreSnapshotJson(state.snapshotJson()), "键空间：迁移后快照恢复成功");
        check(restored.getProject(strProjectId).has_value(), "键空间：快照恢复后 project/ 键存在");
        check(!restored.getPackageMeta(strProjectId).has_value(),
              "键空间：快照恢复后旧键不存在");
        check(restored.getPackageMeta(strPkgA) == std::optional<std::string>(strPkgAJson),
              "键空间：快照恢复后包记录一致");
        restored.close();
        state.close();
    }

    // 读取回退（过渡期）：只有旧键的状态仍能取到项目名；包记录不被当成项目记录。
    const fs::path pathLegacy = pathRoot / "project-keyspace-legacy";
    fs::remove_all(pathLegacy);
    {
        MetaState state(makeEngineConfig(pathLegacy), "node-1");
        state.open();
        check(state.putGeneric(MetaState::cfMeta(), keyPackageMeta(strProjectId), strProjectJson),
              "键空间回退：旧键项目记录已就位");
        state.putPackageMeta(strPkgA, strPkgAJson);
        const auto optFallback = state.getProjectRecord(strProjectId);
        check(optFallback.has_value() &&
                  optFallback->find("演示项目") != std::string::npos,
              "键空间回退：只有旧键时仍读到项目名");
        check(!state.getProjectRecord(strPkgA).has_value(),
              "键空间回退：包记录不被当成项目记录");
        check(!state.getProjectRecord("missing-project").has_value(),
              "键空间回退：不存在的项目返回空");
        // 未迁移节点的快照 → 新节点恢复后跑一次启动迁移，必须收敛到新键。
        MetaState restored(makeEngineConfig(pathRoot / "project-keyspace-legacy-restore"), "node-3");
        restored.open();
        check(restored.restoreSnapshotJson(state.snapshotJson()),
              "键空间回退：未迁移节点快照恢复成功");
        check(!restored.getProject(strProjectId).has_value() &&
                  restored.getProjectRecord(strProjectId).has_value(),
              "键空间回退：恢复后仍是旧键（回退读取可用）");
        const auto migration = restored.migrateProjectKeys(false);
        check(migration.m_bOk && migration.m_u64Migrated == 1,
              "键空间回退：恢复后启动迁移把旧键收敛到新键");
        check(restored.getProject(strProjectId).has_value() &&
                  !restored.getPackageMeta(strProjectId).has_value(),
              "键空间回退：收敛后新键在、旧键删");
        restored.close();
        state.close();
    }
}

// §5.2.5 单元 1：1 包 + N 版本时 listPackageMetaOnly() 恰好返回 1 条（旧接口返回 1+N）。
// 判别性：把 listPackageMetaOnly 改回扫 package/ 前缀不过滤 "/meta" 后缀，本用例立即失败。
void testPkgIndexMetaOnlyAndEnumeration(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "pkgidx-metaonly");
    MetaState state(makeEngineConfig(pathRoot / "pkgidx-metaonly"), "unit");
    state.open();
    const std::string strProject = "proj-idx";
    const std::string strPkg = "pkg-idx-a";
    state.putPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 5));
    for (uint64_t u64Version = 1; u64Version <= 5; ++u64Version) {
        state.putPackageVersion(strPkg, u64Version, "{\"v\":" + std::to_string(u64Version) + "}");
    }
    // 判别性核心：旧接口会返回 1 条 meta + 5 条版本 = 6 条；新接口恰好 1 条。
    const std::vector<std::string> vMeta = state.listPackageMetaOnly();
    check(vMeta.size() == 1, "§5.2：listPackageMetaOnly 对 1 包 5 版本恰好返回 1 条");
    check(vMeta[0].find("\"package_id\"") != std::string::npos,
          "§5.2：返回的是包元数据而非版本记录");

    // 同批索引写：直接按 applyPutPackageMeta 的写集写主记录 + pkgidx，断言可枚举。
    const std::string strPkgB = "pkg-idx-b";
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyPackageMeta(strPkgB),
                                        pkgMetaJson(strProject, strPkgB, 0)));
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), keyPkgIndex(strProject, strPkgB), std::string()));
    check(state.applyBatch(vWrites), "§5.2：主记录 + pkgidx 同批落盘成功");
    const MetaState::IdPage page = state.listPackageIdsByProject(strProject, "", 10);
    check(page.m_vIds.size() == 1 && page.m_vIds[0] == strPkgB,
          "§5.2：listPackageIdsByProject 按序枚举到同批写入的包");
    check(!page.m_bHasMore, "§5.2：未满 limit 时 has_more 为假");
    state.close();
}

// §5.2.5 单元 2：模拟 applyBatch 失败时索引与主记录**同不生效**（同一 WriteBatch 的原子性）。
// 判别性：若实现改成"先 putRaw 主记录、再 putRaw 索引"的两次独立写，第一条会先落盘——
// 本用例的"主记录也未写入"断言会失败。
void testPkgIndexBatchAtomicity(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "pkgidx-batch");
    MetaState state(makeEngineConfig(pathRoot / "pkgidx-batch"), "unit");
    state.open();
    const std::string strProject = "proj-atomic";
    const std::string strPkg = "pkg-atomic";
    // 合法写（主记录 + 索引）后跟一条**非法写**（未知 CF）：applyBatch 在构造批次时
    // 即抛异常，整批都不落盘。逐条独立写则第一条已持久化。
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyPackageMeta(strPkg),
                                        pkgMetaJson(strProject, strPkg, 0)));
    vWrites.push_back(
        MetaState::rawPut(MetaState::cfMeta(), keyPkgIndex(strProject, strPkg), std::string()));
    vWrites.push_back(MetaState::rawPut("no-such-cf", "k", "v"));
    bool bThrew = false;
    try {
        (void)state.applyBatch(vWrites);
    } catch (const std::exception &) {
        bThrew = true;
    }
    check(bThrew, "§5.2：含非法 CF 的批次抛异常（批次未提交）");
    check(!state.getPackageMeta(strPkg).has_value(),
          "§5.2：整批未提交时主记录不落盘（同批原子性）");
    check(state.packageIndexEmpty(),
          "§5.2：整批未提交时索引也不落盘（主记录与索引无分叉）");
    state.close();
}

// §5.2.5 purge 复杂度回归：单包 V=50 版本，purge 的扫描条目数应为 O(P+V)（旧实现 ≈
// (1+V)² 量级）。用 MetaState 的扫描条目计数测试缝做判别。
// 判别性：把 purgeDeletedVersions 外层改回 listPackageMeta（含版本记录），计数跳到 ~2600。
void testPkgIndexPurgeComplexity(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "pkgidx-purge");
    sp::Config config = makeEngineConfig(pathRoot / "pkgidx-purge");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "purge 复杂度：引擎启动");
    waitEngineLeader(engine, "purge 复杂度");

    const std::string strProject = "proj-purge";
    const std::string strPkg = "pkg-purge";
    constexpr int kVersions = 50;
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, kVersions)));
    for (int nVersion = 1; nVersion <= kVersions; ++nVersion) {
        // 非墓碑版本：purge 只扫不回收，纯计扫描量。
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(
                        strPkg, static_cast<uint64_t>(nVersion),
                        publishedVersionJson(strPkg, static_cast<uint64_t>(nVersion), "d", "t",
                                             "2026-01-02T00:00:00Z")));
    }
    MetaState *pMeta = metaStateForTest(engine);
    pMeta->resetScanEntryCount();
    const int nPurged = engine.purgeDeletedVersions(256);
    const uint64_t u64Scanned = pMeta->scanEntryCount();
    check(nPurged == 0, "purge 复杂度：无墓碑版本时不回收");
    // O(P+V)：外层 listPackageMetaOnly 扫 (1+V) 键、内层对唯一包扫 V 键。给 3× 余量。
    const uint64_t u64LinearBound = 3ULL * static_cast<uint64_t>(1 + kVersions);
    check(u64Scanned <= u64LinearBound,
          "purge 复杂度：扫描条目 " + std::to_string(u64Scanned) + " <= O(P+V) 上界 " +
              std::to_string(u64LinearBound));
    check(u64Scanned < static_cast<uint64_t>(1 + kVersions) * (1 + kVersions),
          "purge 复杂度：扫描条目远小于旧实现的 (1+V)²");
    engine.stop();
}

// §5.2.5 分页正确性：>2×limit 个包逐页无重无漏、恰好满页末页 cursor=null、
// 换过滤条件复用旧游标 400、低选择性过滤 + MAX_CANDIDATES 翻页仍推进。
void testPkgIndexPagination(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "pkgidx-page");
    sp::Config config = makeEngineConfig(pathRoot / "pkgidx-page");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "pkgidx 分页：引擎启动");
    waitEngineLeader(engine, "pkgidx 分页");

    const std::string strProject = "proj-page";
    // ① 7 个包，limit=3：逐页翻完无重无漏，恢复顺序为包 ID 升序。
    for (int nIndex = 0; nIndex < 7; ++nIndex) {
        const std::string strPkg = "pkg-" + std::string(nIndex < 10 ? "0" : "") +
                                   std::to_string(nIndex);
        seedPublishedPackage(engine, strProject, strPkg, "d1", "t1");
    }
    PackageQuery query;
    query.m_nLimit = 3;
    query.m_optDevice = "d1";
    std::set<std::string> setSeen;
    std::vector<std::string> vOrder;
    std::string strCursor;
    int nPages = 0;
    while (true) {
        query.m_optCursor = strCursor.empty() ? std::nullopt
                                              : std::optional<std::string>(strCursor);
        const EngineResult res = engine.listPackages(strProject, query);
        check(res.m_nStatus == 200, "pkgidx 分页：每页 200");
        for (const sp::Json &jsItem : res.m_jsBody.value("items", sp::Json::array())) {
            const std::string strId = jsItem.value("package_id", "");
            check(setSeen.insert(strId).second, "pkgidx 分页：无重复项 " + strId);
            vOrder.push_back(strId);
        }
        const sp::Json jsNext = res.m_jsBody.value("next_cursor", sp::Json(nullptr));
        if (jsNext.is_null()) {
            break;
        }
        strCursor = jsNext.get<std::string>();
        if (++nPages > 10) {
            check(false, "pkgidx 分页：翻页未终止（疑似死循环）");
            break;
        }
    }
    check(setSeen.size() == 7, "pkgidx 分页：7 个包全部翻到（无漏）");
    check(vOrder == std::vector<std::string>(setSeen.begin(), setSeen.end()),
          "pkgidx 分页：按包 ID 升序返回");

    // 换过滤条件复用旧游标 => 400（沿用既有指纹语义）。
    {
        PackageQuery q2;
        q2.m_nLimit = 3;
        q2.m_optDevice = "d1";
        q2.m_optCursor = "not-a-real-cursor";
        check(engine.listPackages(strProject, q2).m_nStatus == 400,
              "pkgidx 分页：非法游标 400");
    }

    // ② 恰好满页末页：5 个包、limit=5 → 一页取完、next_cursor=null。
    const std::string strProject2 = "proj-page-exact";
    for (int nIndex = 0; nIndex < 5; ++nIndex) {
        seedPublishedPackage(engine, strProject2,
                             "exact-" + std::to_string(nIndex), "d1", "t1");
    }
    {
        PackageQuery q;
        q.m_nLimit = 5;
        const EngineResult res = engine.listPackages(strProject2, q);
        check(res.m_nStatus == 200 &&
                  res.m_jsBody.value("items", sp::Json::array()).size() == 5,
              "pkgidx 分页：恰好满页返回 5 条");
        check(res.m_jsBody.value("next_cursor", sp::Json(nullptr)).is_null(),
              "pkgidx 分页：恰好满页的末页 next_cursor=null");
    }

    // ③ 低选择性过滤 + MAX_CANDIDATES（10×limit）触顶：25 个包、只有最后 3 个命中，
    //    limit=2 → 第一页扫满 20 个候选仍无命中，游标必须推进；最终仍能翻到全部命中项。
    const std::string strProject3 = "proj-page-lowsel";
    for (int nIndex = 0; nIndex < 25; ++nIndex) {
        char arrName[16];
        std::snprintf(arrName, sizeof(arrName), "low-%02d", nIndex);
        seedPublishedPackage(engine, strProject3, arrName,
                             nIndex >= 22 ? "match" : "nomatch", "t1");
    }
    PackageQuery q3;
    q3.m_nLimit = 2;
    q3.m_optDevice = "match";
    std::set<std::string> setMatched;
    std::string strCursor3;
    int nPages3 = 0;
    bool bFirstPageHadCursor = false;
    while (true) {
        q3.m_optCursor = strCursor3.empty() ? std::nullopt
                                            : std::optional<std::string>(strCursor3);
        const EngineResult res = engine.listPackages(strProject3, q3);
        check(res.m_nStatus == 200, "pkgidx 低选择性：每页 200");
        for (const sp::Json &jsItem : res.m_jsBody.value("items", sp::Json::array())) {
            const std::string strId = jsItem.value("package_id", "");
            check(setMatched.insert(strId).second, "pkgidx 低选择性：无重复项 " + strId);
        }
        const sp::Json jsNext = res.m_jsBody.value("next_cursor", sp::Json(nullptr));
        if (nPages3 == 0 && !jsNext.is_null()) {
            bFirstPageHadCursor = true;
        }
        if (jsNext.is_null()) {
            break;
        }
        strCursor3 = jsNext.get<std::string>();
        if (++nPages3 > 20) {
            check(false, "pkgidx 低选择性：翻页未终止（游标未推进）");
            break;
        }
    }
    check(bFirstPageHadCursor,
          "pkgidx 低选择性：首屏命中不足但触顶，游标仍推进（非 null）");
    check(setMatched.size() == 3, "pkgidx 低选择性：最终翻到全部 3 个命中包");
    engine.stop();
}

// §5.2.5 转换索引：listConversions 只扫本项目；标注工作台准备产生的任务出现在
// listConversions（覆盖 applyPrepareAnnotation 这个隐藏写入点）；recoverExpiredLeases
// 跨项目回收语义不变。
void testConvIndexReadsAndAnnotationPrepare(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "convidx-reads");
    sp::Config config = makeEngineConfig(pathRoot / "convidx-reads");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "convidx：引擎启动");
    waitEngineLeader(engine, "convidx");

    const auto taskJson = [](const std::string &strProjectId, const std::string &strTaskId,
                             const std::string &strState, int64_t i64LeaseMs, int nAttempts) {
        return sp::dumpJson({{"task_id", strTaskId},
                             {"project_id", strProjectId},
                             {"source_package_id", "src"},
                             {"source_version", 1},
                             {"state", strState},
                             {"progress", 0},
                             {"attempts", nAttempts},
                             {"worker_id", "w1"},
                             {"cancel_requested", false},
                             {"lease_expires_ms", i64LeaseMs}});
    };
    // 两个项目各一个 QUEUED 任务；listConversions 只能看到本项目。
    (void)applyCommandForTest(engine, cmd::encodePutConversion(
                                          "task-a1", taskJson("proj-a", "task-a1", "QUEUED", 0, 0)));
    (void)applyCommandForTest(engine, cmd::encodePutConversion(
                                          "task-b1", taskJson("proj-b", "task-b1", "QUEUED", 0, 0)));
    const EngineResult resA = engine.listConversions("proj-a", "", "", 50, "");
    check(resA.m_nStatus == 200, "convidx：listConversions 200");
    const sp::Json jsItemsA = resA.m_jsBody.value("items", sp::Json::array());
    check(jsItemsA.size() == 1 && jsItemsA[0].value("task_id", "") == "task-a1",
          "convidx：listConversions 只返回本项目的任务（不跨项目）");

    // 隐藏写入点：标注准备写的转换任务必须出现在 listConversions。
    const std::string strAnnotTask = "task-annot-1";
    const std::string strAnnotCommand =
        sp::dumpJson({{"op", "prepare_annotation"},
                      {"project_id", "proj-a"},
                      {"package_id", "pkg-annot"},
                      {"task_id", strAnnotTask},
                      {"task_json", taskJson("proj-a", strAnnotTask, "QUEUED", 0, 0)},
                      {"workspace_json", sp::dumpJson(sp::Json::object())},
                      {"raw_digest", "raw"},
                      {"idempotency_key", ""},
                      {"idempotency_response", "{}"}});
    check(sp::parseJsonStrict(applyCommandForTest(engine, strAnnotCommand), "prepare")
              .value("ok", false),
          "convidx：标注准备命令成功");
    const EngineResult resA2 = engine.listConversions("proj-a", "", "", 50, "");
    bool bAnnotVisible = false;
    for (const sp::Json &jsItem : resA2.m_jsBody.value("items", sp::Json::array())) {
        if (jsItem.value("task_id", "") == strAnnotTask) {
            bAnnotVisible = true;
        }
    }
    check(bAnnotVisible, "convidx：标注准备产生的任务出现在 listConversions（隐藏写入点已覆盖）");

    // recoverExpiredLeases 跨项目回收：两个项目各一个已到期 RUNNING 任务，都被回收。
    const int64_t i64Expired = 1;  // 远早于现在
    (void)applyCommandForTest(engine, cmd::encodePutConversion(
                                          "task-a2",
                                          taskJson("proj-a", "task-a2", "RUNNING", i64Expired, 0)));
    (void)applyCommandForTest(engine, cmd::encodePutConversion(
                                          "task-b2",
                                          taskJson("proj-b", "task-b2", "RUNNING", i64Expired, 0)));
    const int nRecovered = engine.recoverExpiredLeases(256);
    check(nRecovered >= 2, "convidx：recoverExpiredLeases 跨项目回收两个到期任务");
    const auto optTaskA2 = conversionRawForTest(engine, "task-a2");
    const auto optTaskB2 = conversionRawForTest(engine, "task-b2");
    check(optTaskA2.has_value() &&
              sp::parseJsonStrict(*optTaskA2, "task").value("state", "") == "QUEUED",
          "convidx：项目 A 的到期任务被重排为 QUEUED");
    check(optTaskB2.has_value() &&
              sp::parseJsonStrict(*optTaskB2, "task").value("state", "") == "QUEUED",
          "convidx：项目 B 的到期任务被重排为 QUEUED（跨项目语义不变）");
    engine.stop();
}

// §5.2.5 幂等清扫：大量未过期 + 少量过期记录，小扫描上限跑多轮——每轮扫描条目
// 不超过上限（10×nLimit），第一轮只删窗内的、后续轮从内存游标续扫直到清干净。
// 判别性：旧实现一次全量扫、无扫描上界，每轮扫描条目数远超上限。
void testIdempotencySweepCursor(const fs::path &pathRoot) {
    fs::remove_all(pathRoot / "idem-sweep-cursor");
    sp::Config config = makeEngineConfig(pathRoot / "idem-sweep-cursor");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nIdempotencyTtlSeconds = 1;  // 1 秒 TTL：created_at 取过去即视为过期
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "幂等续扫：引擎启动");
    waitEngineLeader(engine, "幂等续扫");

    MetaState *pMeta = metaStateForTest(engine);
    const int64_t i64Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    // 30 条记录：其中键 "...-expired-i" 落在字典序尾部（第 26..30 条）。
    // 未过期记录 created_at = now；过期记录 created_at = now - 1 天。
    std::vector<std::string> vWritesKeys;
    std::vector<MetaState::RawWrite> vWrites;
    for (int nIndex = 0; nIndex < 30; ++nIndex) {
        const std::string strKey = "k-" + std::string(nIndex < 10 ? "0" : "") +
                                   std::to_string(nIndex);
        const bool bExpired = nIndex >= 25;
        const int64_t i64Created = bExpired ? i64Now - 86400000 : i64Now;
        vWrites.push_back(MetaState::rawPut(
            MetaState::cfIdempotency(), keyIdempotency("tenant", strKey),
            sp::dumpJson({{"status", 200},
                          {"response", "{}"},
                          {"tenant", "tenant"},
                          {"key", strKey},
                          {"created_at_ms", i64Created}})));
    }
    check(pMeta->applyBatch(vWrites), "幂等续扫：预置 30 条幂等记录");

    const int nScanLimitPerRound = 2 * 10;  // nLimit=2 → 扫描上限 20
    int nTotalDeleted = 0;
    for (int nRound = 0; nRound < 20; ++nRound) {
        pMeta->resetScanEntryCount();
        const int nDeleted = engine.sweepIdempotency(2);
        const uint64_t u64Scanned = pMeta->scanEntryCount();
        check(u64Scanned <= static_cast<uint64_t>(nScanLimitPerRound),
              "幂等续扫：第 " + std::to_string(nRound) + " 轮扫描条目 " +
                  std::to_string(u64Scanned) + " <= 上限 " +
                  std::to_string(nScanLimitPerRound));
        nTotalDeleted += nDeleted;
        if (nDeleted == 0 && u64Scanned == 0) {
            break;
        }
    }
    check(nTotalDeleted == 5, "幂等续扫：恰好回收 5 条过期记录（实删 " +
                                  std::to_string(nTotalDeleted) + "）");
    // 未过期记录必须原样保留。
    int nRemaining = 0;
    for (const MetaState::RawEntry &entry :
         pMeta->scanGenericWithKeys(MetaState::cfIdempotency(), "")) {
        (void)entry;
        ++nRemaining;
    }
    check(nRemaining == 25, "幂等续扫：25 条未过期记录保留（余 " +
                                std::to_string(nRemaining) + "）");
    engine.stop();
}

// §5.2.5 自愈：删光 pkgidx/ 后 listPackages 走回退且打告警；重启后索引被重建。
void testPkgIndexSelfHeal(const fs::path &pathRoot) {
    const fs::path pathRootDir = pathRoot / "pkgidx-selfheal";
    fs::remove_all(pathRootDir);
    sp::Config config = makeEngineConfig(pathRootDir);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strProject = "proj-heal";
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "自愈：引擎启动");
        waitEngineLeader(engine, "自愈");
        seedPublishedPackage(engine, strProject, "heal-pkg", "d1", "t1");

        MetaState *pMeta = metaStateForTest(engine);
        check(!pMeta->packageIndexEmpty(), "自愈：初始索引非空");

        // 手工删光 pkgidx/（模拟 InstallSnapshot 换回无索引旧快照）。
        std::vector<MetaState::RawWrite> vDeletes;
        for (const MetaState::RawEntry &entry :
             pMeta->scanGenericWithKeys(MetaState::cfMeta(), kPrefixPkgIdx)) {
            vDeletes.push_back(MetaState::rawDelete(MetaState::cfMeta(), entry.m_strKey));
        }
        check(pMeta->applyBatch(vDeletes), "自愈：删光 pkgidx/ 成功");
        check(pMeta->packageIndexEmpty(), "自愈：pkgidx/ 已空");

        // 回退路径：索引空而主记录非空 → listPackages 仍返回完整正确结果。
        PackageQuery query;
        query.m_nLimit = 10;
        query.m_optDevice = "d1";
        const EngineResult res = engine.listPackages(strProject, query);
        check(res.m_nStatus == 200 &&
                  res.m_jsBody.value("items", sp::Json::array()).size() == 1,
              "自愈：删光索引后 listPackages 走回退返回完整结果");
        check(sp::Metrics::instance().render().find("sp_pkgidx_stale_total") != std::string::npos,
              "自愈：回退触发 sp_pkgidx_stale_total 告警指标");
        engine.stop();
    }
    // 重启：start() 内全量重建索引，pkgidx/ 恢复。
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "自愈：重启引擎");
        waitEngineLeader(engine, "自愈重启");
        MetaState *pMeta = metaStateForTest(engine);
        check(!pMeta->packageIndexEmpty(), "自愈：重启后索引被重建（非空）");
        const MetaState::IdPage page = pMeta->listPackageIdsByProject(strProject, "", 10);
        check(page.m_vIds.size() == 1 && page.m_vIds[0] == "heal-pkg",
              "自愈：重建后的索引含原包");
        engine.stop();
    }
}

// B5-6.4-04（整批设计 §5.1 前半）：deleteVersion 不得把预读到的整份版本记录写进墓碑。
// 旧实现把 Leader 预读到的版本（含旧 Manifest 与旧 latest_version）整体写回，与
// setManifest / publish 交错时会用陈旧清单覆盖刚写入的新清单；新 cv=3 命令只带定位与
// deleted_at，apply 以状态机当前记录为底只改 state/deleted_at。
// 判据（决策设计 §4「GC 故障/恢复」以外的元数据行 + §5.1）：字段级删除；已 DELETED/PURGED
// 幂等 204 且不重设时间；不存在/跨项目 404；存储/坏结果 503；包头与既有回收政策不变。
// 判别性：把 applyDeletePackageVersion 改回"写命令携带的整份 JSON"或去掉字段级写，
// 清单基线（下面 jsNewManifest 的比对）立即失败。
void testDeletePackageVersionIsFieldLevel(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-b54del";
    const std::string strPackageId = "pkg-b54del";
    const std::string strDeletedAt = "2026-10-16T00:00:00Z";
    fs::remove_all(pathRoot / "b54-del");
    sp::Config config = makeEngineConfig(pathRoot / "b54-del");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "B5-6.4-04 墓碑：引擎启动");
    waitEngineLeader(engine, "B5-6.4-04 墓碑");

    const std::string strDeleteCmd =
        cmd::encodeDeletePackageVersion(strProject, strPackageId, 2, strDeletedAt);
    const sp::Json jsDeleteCmd = sp::parseJsonStrict(strDeleteCmd, "delete cmd");
    check(jsDeleteCmd.value("cv", 0ULL) == cmd::kWorkspaceFreezeCommandVersion,
          "B5-6.4-04 墓碑：删除命令固定在 cv=3");
    check(!jsDeleteCmd.contains("json") && !jsDeleteCmd.contains("manifest") &&
              !jsDeleteCmd.contains("version_json"),
          "B5-6.4-04 墓碑：删除命令不携带版本正文");

    const std::string strPackageJson = sp::dumpJson({{"package_id", strPackageId},
                                                     {"project_id", strProject},
                                                     {"next_version", 3},
                                                     {"latest_version", 1},
                                                     {"created_at", "2026-10-16T00:00:00Z"}});
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageMeta(strPackageId, strPackageJson)),
              "b54del pkg")
              .value("ok", false),
          "B5-6.4-04 墓碑：包记录写入");

    sp::Json jsEntriesOld = sp::Json::array();
    jsEntriesOld.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-old"}});
    sp::Json jsEntriesNew = sp::Json::array();
    jsEntriesNew.push_back({{"path", "ds/meta/info.json"}, {"role", "raw"}, {"blob_id", "b-new"}});
    const auto fnVersionJson = [&](const sp::Json &jsEntries, const std::string &strDigest,
                                   const std::string &strState) {
        return sp::dumpJson({{"package_id", strPackageId},
                             {"version", 2},
                             {"expected_parent_version", 1},
                             {"state", strState},
                             {"created_at", "2026-10-16T00:00:00Z"},
                             {"manifest_digest", strDigest},
                             {"manifest",
                              {{"metadata", sp::Json::object()}, {"entries", jsEntries}}}});
    };
    const sp::Json jsNewManifest = {{"metadata", sp::Json::object()},
                                    {"entries", jsEntriesNew}};
    // 版本 2 先是草稿（清单 M1），随后并发的 setManifest 把它改成 M2。
    check(sp::parseJsonStrict(applyCommandForTest(engine,
                                                  cmd::encodePutPackageVersion(
                                                      strPackageId, 2,
                                                      fnVersionJson(jsEntriesOld, "d1", "DRAFT"))),
                              "b54del v2 old")
              .value("ok", true),
          "B5-6.4-04 墓碑：写入草稿版本 2（旧清单）");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutPackageVersionIfState(
                                              strPackageId, 2,
                                              fnVersionJson(jsEntriesNew, "d2", "DRAFT"), "DRAFT")),
              "b54del v2 setmanifest")
              .value("ok", true),
          "B5-6.4-04 墓碑：并发的 setManifest 把版本 2 的清单换成 M2");

    const sp::Json jsDeleted = sp::parseJsonStrict(applyCommandForTest(engine, strDeleteCmd),
                                                   "b54del delete");
    check(jsDeleted.value("ok", false) &&
              jsDeleted.value("response", sp::Json::object()).value("deleted", false),
          "B5-6.4-04 墓碑：字段级删除成功");
    const auto fnVersionRaw = [&]() {
        return metaStateForTest(engine)->getGeneric(MetaState::cfMeta(),
                                                    keyPackageVersion(strPackageId, 2));
    };
    const auto optAfter = fnVersionRaw();
    check(optAfter.has_value(), "B5-6.4-04 墓碑：版本记录仍然存在（逻辑删除）");
    const sp::Json jsAfter = sp::parseJsonStrict(optAfter.value_or("{}"), "b54del after");
    check(jsAfter.value("state", std::string()) == "DELETED",
          "B5-6.4-04 墓碑：state 置为 DELETED");
    check(jsAfter.value("deleted_at", std::string()) == strDeletedAt,
          "B5-6.4-04 墓碑：deleted_at 取自命令（Leader 决定，apply 不读时钟）");
    check(sp::canonicalJson(jsAfter["manifest"]) == sp::canonicalJson(jsNewManifest),
          "B5-6.4-04 墓碑：不把预读到的旧清单写回（墓碑只改 state/deleted_at）");
    check(jsAfter.value("latest_version", 0ULL) == 1ULL,
          "B5-6.4-04 墓碑：版本记录里的发布头快照不下顺带改变");

    // 重复删除：幂等、不重设时间。
    const sp::Json jsDeletedAgain = sp::parseJsonStrict(applyCommandForTest(engine, strDeleteCmd),
                                                        "b54del delete again");
    check(jsDeletedAgain.value("ok", false) &&
              !jsDeletedAgain.value("response", sp::Json::object()).value("deleted", true),
          "B5-6.4-04 墓碑：重复删除幂等返回（不重复删除）");
    const sp::Json jsAfterAgain =
        sp::parseJsonStrict(fnVersionRaw().value_or("{}"), "b54del after again");
    check(jsAfterAgain.value("deleted_at", std::string()) == strDeletedAt,
          "B5-6.4-04 墓碑：重复删除不重设删除时间");

    // 跨项目 / 不存在：404 not_found，记录不动。
    const sp::Json jsCrossProject = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeletePackageVersion("other-project", strPackageId, 2,
                                                                    strDeletedAt)),
        "b54del cross");
    check(!jsCrossProject.value("ok", true) &&
              jsCrossProject.value("code", std::string()) == "not_found",
          "B5-6.4-04 墓碑：跨项目删除 -> not_found（404）");
    const sp::Json jsMissingVersion = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeletePackageVersion(strProject, strPackageId, 9,
                                                                    strDeletedAt)),
        "b54del missing");
    check(!jsMissingVersion.value("ok", true) &&
              jsMissingVersion.value("code", std::string()) == "not_found",
          "B5-6.4-04 墓碑：不存在的版本 -> not_found（404）");

    // Leader 入口：204 且对外读已删除版本返回 410；再次删除仍 204。
    check(sp::parseJsonStrict(applyCommandForTest(engine,
                                                  cmd::encodePutPackageVersion(
                                                      strPackageId, 3,
                                                      sp::dumpJson(
                                                          {{"package_id", strPackageId},
                                                           {"version", 3},
                                                           {"expected_parent_version", 1},
                                                           {"state", "DRAFT"},
                                                           {"created_at", "2026-10-16T00:00:00Z"},
                                                           {"manifest_digest", "d3"},
                                                           {"manifest", jsNewManifest}}))),
                              "b54del v3")
              .value("ok", true),
          "B5-6.4-04 墓碑：写入草稿版本 3");
    check(engine.deleteVersion(strProject, strPackageId, 3).m_nStatus == 204,
          "B5-6.4-04 墓碑：Leader 删除返回 204");
    check(engine.deleteVersion(strProject, strPackageId, 3).m_nStatus == 204,
          "B5-6.4-04 墓碑：重复删除仍返回 204");
    check(engine.getVersion(strProject, strPackageId, 3).m_nStatus == 410,
          "B5-6.4-04 墓碑：已删除版本对外读取返回 410");
    check(engine.deleteVersion("other-project", strPackageId, 3).m_nStatus == 404,
          "B5-6.4-04 墓碑：跨项目删除返回 404");
    check(engine.deleteVersion(strProject, strPackageId, 9).m_nStatus == 404,
          "B5-6.4-04 墓碑：不存在的版本删除返回 404");
    engine.stop();
}

// 采集时间筛选按时间点比较：不同 UTC 偏移与小数秒的同一时刻必须等价，边界按 RFC 3339
// 解析；非法边界是请求错误，非法采集时间在带时间筛选时不命中。
// 判别性：恢复字符串比较后，00:00:00.500Z 在 [00:00:00Z,00:00:01Z) 内会被排除、
// 08:00:00+08:00 会被当成晚 8 小时，断言失败。
void testPkgListCaptureTimeUsesInstants(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "pkgidx-capture");
    sp::Config config = makeEngineConfig(pathRoot / "pkgidx-capture");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "采集时间筛选：引擎启动");
    waitEngineLeader(engine, "采集时间筛选");
    const std::string strProject = "proj-capture";
    const auto fnSeed = [&](const std::string &strPackage, const std::string &strCaptured) {
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(
                        strPackage, pkgMetaJson(strProject, strPackage, 1)));
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(
                        strPackage, 1,
                        publishedVersionJson(strPackage, 1, "d1", "t1", strCaptured)));
    };
    fnSeed("cap-exact", "2026-01-01T00:00:00Z");
    fnSeed("cap-ms", "2026-01-01T00:00:00.500Z");
    fnSeed("cap-offset", "2026-01-01T08:00:00+08:00");
    fnSeed("cap-900", "2026-01-01T00:00:00.900Z");
    fnSeed("cap-before", "2025-12-31T23:59:59.999Z");
    fnSeed("cap-upper", "2026-01-01T00:00:01Z");
    fnSeed("cap-bad", "not-a-time");
    // 超过 9 位的小数也必须按数值比较，不能被截断成同一个时刻。
    fnSeed("cap-long1", "2026-01-01T00:00:00.5000000001Z");
    fnSeed("cap-long3", "2026-01-01T00:00:00.5000000003Z");

    const auto fnList = [&](const PackageQuery &query, const std::string &strWhat) {
        const EngineResult res = engine.listPackages(strProject, query);
        std::set<std::string> setIds;
        if (res.m_nStatus == 200) {
            for (const sp::Json &jsItem :
                 res.m_jsBody.value("items", sp::Json::array())) {
                setIds.insert(jsItem.value("package_id", std::string()));
            }
        }
        check(res.m_nStatus == 200, strWhat + "：200");
        return setIds;
    };

    PackageQuery qWhole;
    qWhole.m_nLimit = 100;
    qWhole.m_optFrom = "2026-01-01T00:00:00Z";
    qWhole.m_optTo = "2026-01-01T00:00:01Z";
    const std::set<std::string> setExpectedWhole = {"cap-exact", "cap-ms", "cap-offset",
                                                    "cap-900", "cap-long1", "cap-long3"};
    check(fnList(qWhole, "整秒区间") == setExpectedWhole,
          "采集时间筛选：小数秒/带偏移的同一时刻都命中，上界排他");

    PackageQuery qFractional;
    qFractional.m_nLimit = 100;
    qFractional.m_optFrom = "2026-01-01T00:00:00.800Z";
    qFractional.m_optTo = "2026-01-01T00:00:01Z";
    check(fnList(qFractional, "小数秒边界") == std::set<std::string>({"cap-900"}),
          "采集时间筛选：小数秒边界按时间点比较（0.900 命中、0.500 排除）");

    PackageQuery qLongFraction;
    qLongFraction.m_nLimit = 100;
    qLongFraction.m_optFrom = "2026-01-01T00:00:00.5000000002Z";
    qLongFraction.m_optTo = "2026-01-01T00:00:01Z";
    check(fnList(qLongFraction, "超长小数") ==
              std::set<std::string>({"cap-900", "cap-long3"}),
          "采集时间筛选：超过 9 位的小数按完整精度比较（0.5000000001 排除、0.5000000003 命中）");

    PackageQuery qNoFilter;
    qNoFilter.m_nLimit = 100;
    check(fnList(qNoFilter, "无时间筛选").size() == 9,
          "采集时间筛选：无时间筛选时不解析采集时间，旧/坏值原样保留");

    PackageQuery qBadBound;
    qBadBound.m_nLimit = 100;
    qBadBound.m_optFrom = "2026-01-01T00:00:00";
    const EngineResult resBad = engine.listPackages(strProject, qBadBound);
    check(resBad.m_nStatus == 400 &&
              resBad.m_jsBody["error"].value("code", std::string()) == "invalid_request",
          "采集时间筛选：非法 RFC 3339 边界 -> 400 invalid_request");
    engine.stop();
}

int runEngineIndexUnitTests(const fs::path &pathRoot) {
    testProjectIdCannotBeUsedAsPackageId(pathRoot);
    // 项目记录与包记录的键空间分离。
    testProjectKeyspaceMigration(pathRoot);
    testDeletePackageVersionIsFieldLevel(pathRoot);
    // listPackageMeta 前缀与二级索引。
    testPkgIndexMetaOnlyAndEnumeration(pathRoot);
    testPkgIndexBatchAtomicity(pathRoot);
    testPkgIndexPurgeComplexity(pathRoot);
    testPkgIndexPagination(pathRoot);
    testPkgListCaptureTimeUsesInstants(pathRoot);
    testConvIndexReadsAndAnnotationPrepare(pathRoot);
    testIdempotencySweepCursor(pathRoot);
    testPkgIndexSelfHeal(pathRoot);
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
    return runEngineIndexUnitTests(pathRoot) == 0 ? 0 : 1;
}
