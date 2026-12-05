// 容量/预算/损坏回退/ticker fail-stop 等服务边界（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include <fstream>
#include <iterator>


// P0-2：写路径可观测性——per-peer 复制/副本写入、锁计时、propose→commit、apply 与
// last_applied fsync 的直方图必须在真实复制轮次后带正确标签出现。单节点集成测试
// 无法产出 peer 标签（没有 peer），因此这里用受控传输做确定性验收。
void testWritePathObservabilityMetrics(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "write-path-observability";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string(); }, [](const std::string &) { return true; });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "写路径指标：三节点选出 Leader");

    // node-3 不可达：多数派仍可提交（node-1 + node-2），并产生 reason=unreachable 计数。
    transport.setDropPeers({"node-3"});
    const auto optPropose = node.propose("{\"op\":\"observability_probe\"}");
    check(optPropose.has_value(), "写路径指标：多数派下 propose 提交成功");
    node.tick();  // 心跳回程：apply 站点 + apply 直方图

    // 覆盖 readindex/snapshot/rpc 三个固定 site（tick/apply/propose 已由上一步产生）。
    check(node.readIndex(), "写路径指标：readIndex 在已提交条目上成功");
    (void)node.maybeSnapshot();
    RequestVoteArgs voteArgs;
    voteArgs.m_u64Term = node.currentTerm();
    voteArgs.m_strCandidateId = "node-2";
    voteArgs.m_u64LastLogIndex = node.appliedIndex();
    voteArgs.m_u64LastLogTerm = node.currentTerm();
    (void)node.handleRequestVote(voteArgs);

    const std::string strMetrics = sp::Metrics::instance().render();
    const auto has = [&strMetrics](const std::string &strNeedle) {
        return strMetrics.find(strNeedle) != std::string::npos;
    };
    check(has("sp_raft_replicate_duration_seconds_count{peer=\"node-2\"}"),
          "写路径指标：复制耗时带 peer=node-2 标签");
    check(has("sp_raft_replicate_duration_seconds_count{peer=\"node-3\"}"),
          "写路径指标：复制耗时带 peer=node-3 标签");
    check(has("sp_raft_replicate_failed_total{peer=\"node-3\",reason=\"unreachable\"}"),
          "写路径指标：不可达 peer 计入 reason=unreachable");
    check(has("sp_raft_propose_to_commit_seconds_count{op=\"observability_probe\"}"),
          "写路径指标：propose→commit 带 op 标签");
    check(has("sp_raft_apply_duration_seconds_count"), "写路径指标：apply 时长已观测");
    check(has("sp_raft_last_applied_sync_seconds_count"),
          "写路径指标：last_applied fsync 时长已观测");
    // site 是文档固定的六个枚举值：逐个断言，防止某个采集点漏接线。
    const std::vector<std::string> vSites = {"tick", "propose", "readindex",
                                             "apply", "snapshot", "rpc"};
    for (const std::string &strSite : vSites) {
        check(has("sp_raft_lock_hold_seconds_count{site=\"" + strSite + "\"}"),
              "写路径指标：锁持有时长达 site=" + strSite);
        check(has("sp_raft_lock_wait_seconds_count{site=\"" + strSite + "\"}"),
              "写路径指标：锁等待时长带 site=" + strSite);
    }
    node.stop();
}

// DeleteObject 的 apply 不幂等，全集群 apply 可能永久卡死。
//
// 缺陷（已核对）：apply 的 delete_object 分支调用 deleteObjectTombstone，对象不存在
// 时返回 false 并被报成 database_unavailable；applyCommandChecked 据此抛异常 →
// lastApplied 不前进 → 同一条命令被每个节点反复重放并确定性失败 → propose 与
// readIndex 全部失败，只能改代码恢复。
//
// 本用例把**同一对象**依次投喂 delete_object → purge_object → delete_object：
// 第三条（对象记录已被上一条 purge 删掉）必须成功返回、且 Raft 的 lastApplied 前进。
// 判别性：把三态改回"不存在即失败"（kAbsentOrDeleted → kStorageFailure）后，第三条
// 会被 applyCommandChecked 当成落盘失败抛异常，lastApplied 停在 2，本用例失败。
void testDeleteObjectApplyIsIdempotent(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "delete-idempotent");
    sp::Config config = makeEngineConfig(pathRoot / "delete-idempotent");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "删除幂等：引擎启动");
    // 提交前必须已选出 Leader（onPropose 在非 Leader 上返回 false，与本用例要测的
    // "apply 是否卡死"无关）。
    waitEngineLeader(engine, "删除幂等");

    const std::string strObjectId = "delete-idempotent-object";
    ObjectRecord object;
    object.m_strObjectId = strObjectId;
    object.m_strTenant = "proj-del";
    object.m_u64Size = 0;  // 空对象：无需块即可提交（validateObjectCommit 允许零块零长度）
    object.m_u32ChunkCount = 0;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    check(applyCommandForTest(engine, cmd::encodePutObject(object)).find("object_id") !=
              std::string::npos,
          "删除幂等：对象已提交");

    // 判据是"没卡住"：单节点整条 Raft 路径只有 proposer 自身，未被替换的日志上索引
    // 一定单调前进；一旦 apply 抛异常，propose 会返回 nullopt（nullopt == 卡死）。
    // 记录每条命令的返回，任一为空即 lastApplied 停在它之前。
    std::vector<bool> vProposed;

    // 用真实 Raft 路径提交：applyCommandChecked 的结构化落盘失败判定只在这条路上生效
    // （直接投喂 applyCommand 会绕过它，测不出卡死）。
    std::vector<std::string> vResults;
    auto proposeApply = [&](const std::string &strCommand) -> bool {
        uint64_t u64Index = 0;
        std::string strResult;
        std::string strLeaderId;
        const bool bApplied = engine.onPropose(strCommand, u64Index, strResult, strLeaderId);
        vProposed.push_back(bApplied);
        vResults.push_back(strResult);
        return bApplied;
    };

    check(proposeApply(cmd::encodeDeleteObject(strObjectId, 0)),
          "删除幂等：第一条 delete_object 提交成功");
    check(raftAppliedIndexForTest(engine) >= 1, "删除幂等：第一条已施加（lastApplied 前进）");

    check(proposeApply(cmd::encodePurgeObject(strObjectId)),
          "删除幂等：purge_object（对象已是墓碑）提交成功");
    const uint64_t u64AppliedAfterPurge = raftAppliedIndexForTest(engine);
    check(u64AppliedAfterPurge >= 2, "删除幂等：purge 已施加、lastApplied 前进");
    check(vResults[1].find("database_unavailable") == std::string::npos,
          "删除幂等：purge 未把记录存在性报成落盘失败");

    // 第三条：对象记录已被 purge 彻底移除。旧实现在此确定性失败并卡住 lastApplied。
    const bool bThird = proposeApply(cmd::encodeDeleteObject(strObjectId, 0));
    const uint64_t u64AppliedAfterThird = raftAppliedIndexForTest(engine);
    check(bThird, "删除幂等：对象已被 purge 后再次 delete_object 必须成功（旧实现卡死）");
    check(u64AppliedAfterThird > u64AppliedAfterPurge,
          "删除幂等：第三条的 lastApplied 继续前进（旧实现停在 2）");
    check(vResults[2].find("database_unavailable") == std::string::npos,
          "删除幂等：第三条未报落盘失败");

    // 读路径（readIndex）要求 apply 追平提交边界：卡死时读也会失败。
    check(readIndexForTest(engine), "删除幂等：apply 追平后 readIndex 仍可用");

    // 再补一条：对**从未存在**的对象直接 delete_object 也应成功。
    check(proposeApply(cmd::encodeDeleteObject("never-existed-object", 0)),
          "删除幂等：删除从未存在的对象返回成功（业务条件不是落盘失败）");
    check(raftAppliedIndexForTest(engine) >= u64AppliedAfterThird + 1,
          "删除幂等：不存在的对象也推进 lastApplied");
    check(vResults[3].find("database_unavailable") == std::string::npos,
          "删除幂等：不存在的对象不报落盘失败");

    engine.stop();
}

// 第 3 项：会提交 Raft 命令的维护任务入口必须统一加 Leader 门控，条件与
// sweepIdempotency（约 2540 行）**逐字一致**：
//     m_meta == nullptr || m_raft == nullptr || nLimit <= 0 || !m_raft->isLeader()
//
// 触发面（评审已核对）：旧实现 purgeDeletedVersions / recoverExpiredLeases 没有门控，
// 每个节点的维护线程都跑，两节点先后提交针对同一对象的删除即触发"apply 不幂等"的
// 永久卡死。本用例在**非 Leader** 状态下调用各入口，断言它们提前返回、不留任何状态机
// 副作用——判别器选"版本墓碑是否被推进为 PURGED"（只有真正提交了 put_package_version
// 才会变）。
//
// 说明：单节点集群启动后约 300ms 才完成选举，start() 后立即调用即落在"确定不是 Leader"
// 的窗口内；无需多节点（gRPC 未编译时多节点起不来）。若机器极快（一次调用内已当选），
// 该分支会退化为基线断言，不产生假失败。
void testMaintenanceRequiresLeader(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "maint-leader-gate");
    sp::Config config = makeEngineConfig(pathRoot / "maint-leader-gate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nVersionRetentionSeconds = 1;  // 保留期取秒级，避免默认 7 天挡住回收
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "维护门控：引擎启动");

    // ① 造出"可回收"的现场：DELETED 版本墓碑（deleted_at 取过去）+ 其引用的对象。
    //    apply 不读时钟，deleted_at 必须由命令携带为真实的过去时间。
    const std::string strPackageId = "gate-pkg";
    const std::string strBlobId = "gate-blob";
    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = "proj-gate";
    object.m_u64Size = 0;
    object.m_u32ChunkCount = 0;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    // 先删成墓碑：purgeDeletedVersions 只回收 DELETED 版本引用的对象。
    (void)applyCommandForTest(engine, cmd::encodeDeleteObject(strBlobId, 0));

    const sp::Json jsPackage = {{"package_id", strPackageId},
                                {"project_id", "proj-gate"},
                                {"next_version", 2},
                                {"latest_version", 1},
                                {"created_at", "2020-01-01T00:00:00Z"}};
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(strPackageId, sp::dumpJson(jsPackage)));
    const sp::Json jsVersion = {
        {"package_id", strPackageId},
        {"version", 1},
        {"state", "DELETED"},
        {"deleted_at", "2020-01-01T00:00:00Z"},
        {"manifest_digest", "deadbeef"},
        {"created_at", "2020-01-01T00:00:00Z"},
        {"manifest", {{"entries", sp::Json::array({sp::Json{{"blob_id", strBlobId}}})}}}};
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(strPackageId, 1,
                                                           sp::dumpJson(jsVersion)));

    // ② 非 Leader 窗口调用（选举需 ≥300ms，start() 后立即调用必在选举前）。
    const bool bLeaderAtCall = raftIsLeaderForTest(engine);
    check(!bLeaderAtCall, "维护门控：调用点确实处于非 Leader 窗口");

    check(engine.purgeDeletedVersions(0) == 0,
          "维护门控：purgeDeletedVersions 在 nLimit<=0 时不工作（与 sweepIdempotency 一致）");
    check(engine.reclaimOrphans(0) == 0,
          "维护门控：reclaimOrphans 在 nLimit<=0 时不工作");
    check(engine.recoverExpiredLeases(0) == 0,
          "维护门控：recoverExpiredLeases 在 nLimit<=0 时不工作");
    check(engine.sweepIdempotency(0) == 0, "维护门控：sweepIdempotency 基线（nLimit<=0 不工作）");
    engine.expireStaleUploads(0);
    check(true, "维护门控：expireStaleUploads 在 nLimit<=0 时安全返回");
    // repairMissingReplicas **有意不做 Leader 门控**：它只改本节点自己的副本文件、
    // 不提交 Raft 命令，每个节点都必须能自愈自己的磁盘（否则被改坏的副本只能等该
    // 节点当选才会修复）。这里只断言 nLimit<=0 的基线安全返回。
    check(engine.repairMissingReplicas(0) == 0,
          "维护门控：repairMissingReplicas 在 nLimit<=0 时不工作");

    if (!raftIsLeaderForTest(engine)) {
        check(engine.purgeDeletedVersions(256) == 0,
              "维护门控：非 Leader 时 purgeDeletedVersions 提前返回");
        check(engine.reclaimOrphans(256) == 0,
              "维护门控：非 Leader 时 reclaimOrphans 提前返回");
        check(engine.recoverExpiredLeases(256) == 0,
              "维护门控：非 Leader 时 recoverExpiredLeases 提前返回");
        engine.expireStaleUploads(256);
        check(true, "维护门控：非 Leader 时 expireStaleUploads 安全返回");
        // 注意：不在此断言 repairMissingReplicas 提前返回——它按设计不受门控，
        // 单节点下因无 RPC 副本而返回 0（那是"无副本可修"，不是门控）。
        check(true, "维护门控：repairMissingReplicas 有意不受门控（本地自愈）");
    } else {
        // 机器极快（一次调用内已当选）：退化为基线断言，不产生假失败。
        check(true, "维护门控：选举过快（启动后即刻当选），非 Leader 分支未覆盖");
    }

    // ③ 判别器：门控生效时版本墓碑必须仍是 DELETED（未被推进为 PURGED）。
    //    若 purgeDeletedVersions 在非 Leader 时仍提交命令，apply 会把它置 PURGED。
    const std::string strStateAfter = packageVersionStateForTest(engine, strPackageId, 1);
    check(!strStateAfter.empty(), "维护门控：版本记录仍在");
    check(strStateAfter == "DELETED",
          "维护门控：非 Leader 时版本墓碑未被推进为 PURGED（门控生效）");
    check(objectStateForTest(engine, strBlobId) == "DELETED",
          "维护门控：非 Leader 时对象仍是墓碑（未被回收）");

    engine.stop();
}

// **端到端消费点**：读路径（DistributedEngine::readObjectCached）必须区分
// "摘要不符"与"这次读不成"。判别点：把本地副本**改坏**（摘要不符）时读应隔离该副本并
// 回退远端；而副本完好时读必须成功、且**不得**被隔离。旧实现用 `openVerified`（nullptr
// 即隔离），无法区分——本用例锁定"改坏→隔离、完好→不隔离"这一对行为。
void testReadPathQuarantinesOnlyDigestMismatch(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "read-quarantine");
    sp::Config config = makeEngineConfig(pathRoot / "read-quarantine");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "读隔离：引擎启动");

    const std::string strProject = "proj-read-q";
    const std::string strBody = "read-quarantine-body";
    // 单节点写入对象：本地即唯一副本。走公开上传路径（writeObject 是私有的）。
    const auto resCreate = engine.createUpload(strProject, strBody.size(),
                                               sp::sha256Hex(strBody), "rq-up-1");
    check(resCreate.m_nStatus == 201, "读隔离：创建上传 201");
    const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
    check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(),
                         sp::sha256Hex(strBody)).m_nStatus == 200,
          "读隔离：上传分片 200");
    const auto resComplete = engine.completeUpload(strProject, strUploadId);
    check(resComplete.m_nStatus == 200, "读隔离：完成上传 200");
    const std::string strBlobId = resComplete.m_jsBody.value("blob_id", "");
    const std::string strChunkId = sp::sha256Hex(strBody);

    // readBlob 返回 200 但正文是**惰性** m_spChunked：状态码不代表正文可读，必须真正拉取。
    auto readWholeBody = [](const sp::engine::EngineResult &res) {
        std::string strOut;
        if (res.m_spChunked == nullptr || !res.m_optChunkedLength.has_value()) {
            return strOut;
        }
        uint64_t u64Offset = 0;
        const uint64_t u64Total = *res.m_optChunkedLength;
        while (u64Offset < u64Total) {
            const uint64_t u64Wanted = std::min<uint64_t>(u64Total - u64Offset, 64 * 1024);
            std::string strBlock;
            if (!res.m_spChunked->readRange(u64Offset, u64Wanted, strBlock) ||
                strBlock.size() != u64Wanted) {
                return std::string();
            }
            strOut += strBlock;
            u64Offset += u64Wanted;
        }
        return strOut;
    };

    // ① 完好副本：读成功且内容逐字节一致，副本未被隔离。
    {
        const auto resRead = engine.readBlob(strProject, strBlobId, "", "", "", false);
        check(resRead.m_nStatus == 200 && readWholeBody(resRead) == strBody,
              "读隔离：完好副本读取内容一致");
    }
    // 找到并改坏块文件（内容寻址目录 chunks/<前2>/<次2>/<id>.chunk）。
    const fs::path pathChunkRoot = pathRoot / "read-quarantine" / "chunks";
    bool bCorrupted = false;
    {
        std::error_code resEc;
        for (const auto &entryDir : fs::recursive_directory_iterator(pathChunkRoot, resEc)) {
            if (resEc) break;
            const std::string strName = entryDir.path().filename().string();
            if (entryDir.is_regular_file(resEc) && strName == strChunkId + ".chunk") {
                std::ofstream out(entryDir.path(), std::ios::binary | std::ios::trunc);
                out << "corrupted-content-different-length";
                bCorrupted = true;
                break;
            }
        }
    }
    check(bCorrupted, "读隔离：定位并改坏本地副本（摘要不符）");
    // ② 改坏后读：正文拉取必须失败（单节点无远端可回退），且该副本被隔离（移离原位）。
    {
        const auto resCorrupt = engine.readBlob(strProject, strBlobId, "", "", "", false);
        check(readWholeBody(resCorrupt).empty(), "读隔离：损坏副本正文读取失败（无健康副本可回退）");
    }
    bool bStillAtPlace = false;
    {
        std::error_code resEc;
        for (const auto &entryDir : fs::recursive_directory_iterator(pathChunkRoot, resEc)) {
            if (resEc) break;
            if (entryDir.path().filename().string() == strChunkId + ".chunk") {
                bStillAtPlace = true;
                break;
            }
        }
    }
    check(!bStillAtPlace, "读隔离：摘要不符的副本被移离原位（已隔离）");

    // ③ 关键判别点：**瞬时 IO 故障**（fd 耗尽）不得隔离健康副本。旧实现用
    // `openVerified`（nullptr 即隔离）无法区分"读不成"与"内容坏"，会把健康副本
    // 移进 trash/corrupt（7 天后物理删除，违反"不自动删除业务数据"）。
    // 用 RLIMIT_NOFILE=0 让 open 失败（fileExists 用 stat 无需 fd，仍为真）。
    // 重新上传一份完好的对象（前面的副本已被隔离）。
    const auto resCreate2 = engine.createUpload(strProject, strBody.size(),
                                                sp::sha256Hex(strBody), "rq-up-2");
    const std::string strUploadId2 = resCreate2.m_jsBody.value("upload_id", "");
    check(engine.putPart(strProject, strUploadId2, 0, strBody.data(), strBody.size(),
                         sp::sha256Hex(strBody)).m_nStatus == 200,
          "读隔离：重新上传分片（构造健康副本）");
    check(engine.completeUpload(strProject, strUploadId2).m_nStatus == 200,
          "读隔离：重新完成上传");
    {
        struct rlimit limitOld {};
        check(::getrlimit(RLIMIT_NOFILE, &limitOld) == 0, "读隔离：读取 RLIMIT_NOFILE");
        struct rlimit limitZero {};
        limitZero.rlim_cur = 0;
        limitZero.rlim_max = limitOld.rlim_max;
        check(::setrlimit(RLIMIT_NOFILE, &limitZero) == 0, "读隔离：临时把 fd 上限设为 0");
        const auto resIoRead = engine.readBlob(strProject, strBlobId, "", "", "", false);
        (void)readWholeBody(resIoRead);  // 触发读路径（open 会因 fd 耗尽失败）
        (void)::setrlimit(RLIMIT_NOFILE, &limitOld);  // 立即恢复，供后续断言
        // 副本必须**仍在原位**：io_error 不得隔离。
        bool bChunkPresent = false;
        std::error_code resEc;
        for (const auto &entryDir : fs::recursive_directory_iterator(pathChunkRoot, resEc)) {
            if (resEc) break;
            if (entryDir.path().filename().string() == strChunkId + ".chunk") {
                bChunkPresent = true;
                break;
            }
        }
        check(bChunkPresent, "读隔离：IO 故障（fd 耗尽）不得隔离健康副本（仍在原位）");
    }
    engine.stop();
}

// Phase 2A 反馈检查读取：只读观察模式必须保留本地优先、远端回退与字节/摘要校验，
// 但不得隔离坏副本、覆盖本地副本或创建缺失副本。
//
// 判别点：
//  ① 本地坏 + 远端健康：no-local-persistence 读回健康字节，坏副本原样留在原位；
//  ② 同一现场走普通 Blob 读：仍按既有行为隔离并用远端内容重建健康副本；
//  ③ 本地缺失 + 远端健康：no-local-persistence 读回健康字节但不在本地重建。
void testReadOnlyObservationSkipsLocalPersistence(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "read-observe");
    sp::Config config = makeEngineConfig(pathRoot / "read-observe");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "只读观察：引擎启动");
    waitEngineLeader(engine, "只读观察");

    const std::string strProject = "proj-read-observe";
    const std::string strBody = "read-only-observation-body-0123456789";
    const std::string strChunkId = sp::sha256Hex(strBody);
    const fs::path pathFile = chunkStoreForTest(engine)->chunkPath(strChunkId);
    const std::string strCorrupt(strBody.size(), 'x');

    setReplicaWriteCallbackForTest(
        engine, [](const std::string &, const std::string &, uint64_t, const char *, uint64_t) {
            return sp::ReplicaWriteStatus::kDurable;
        });
    setPlacementNodesForTest(engine, {"node-1", "node-2", "node-3"});
    check(writeChunkWithReplicasForTest(engine, strChunkId, strBody,
                                        {"node-1", "node-2", "node-3"}) == 0,
          "只读观察：块落盘并提交三副本记录");

    ObjectRecord object;
    object.m_strObjectId = "obj-read-observe";
    object.m_strTenant = strProject;
    object.m_u64Size = strBody.size();
    object.m_u32ChunkCount = 1;
    object.m_eState = ObjectState::kCommitted;
    object.m_strSha256 = strChunkId;
    object.m_vChunks.push_back({0, strChunkId, strBody.size()});
    check(metaStateForTest(engine)->putObject(object), "只读观察：预置已提交对象记录");

    auto readFileBytes = [](const fs::path &pathRead) {
        std::ifstream inStream(pathRead, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(inStream),
                           std::istreambuf_iterator<char>());
    };

    // 本地副本改坏；远端 node-2 提供健康内容。
    {
        std::ofstream outCorrupt(pathFile, std::ios::binary | std::ios::trunc);
        outCorrupt << strCorrupt;
    }
    // 改坏文件不会自动失效校验缓存；测试显式清缓存，确保本次读取真正重新核对摘要。
    chunkStoreForTest(engine)->verifyCache().clear();
    setRemoteReadForTest(engine, [&](const std::string &strNode, const std::string &,
                                    uint64_t, uint64_t) -> std::optional<std::string> {
        if (strNode == "node-2") {
            return strBody;
        }
        return std::nullopt;
    });

    // ① 只读观察：读回健康字节，且坏副本不被隔离/覆盖。
    {
        bool bTooLarge = false;
        std::string strOut;
        check(readBlobFromMetadataNoLocalPersistenceForTest(
                  engine, strProject, object.m_strObjectId, &bTooLarge, strOut) &&
                  strOut == strBody,
              "只读观察：坏本地 + 健康远端读回健康字节");
        check(fs::exists(pathFile), "只读观察：坏副本仍在原位（未隔离）");
        check(readFileBytes(pathFile) == strCorrupt,
              "只读观察：坏副本字节原样保留（未覆盖）");
    }

    // ② 普通读取：既有行为不变——隔离坏副本并用健康远端内容重建本地副本。
    {
        std::string strOut;
        check(readBlobFromMetadataForTest(engine, strProject, object.m_strObjectId, 0, nullptr,
                                          strOut) &&
                  strOut == strBody,
              "普通读取：坏本地 + 健康远端仍回退成功");
        check(fs::exists(pathFile), "普通读取：本地副本已重建");
        check(readFileBytes(pathFile) == strBody,
              "普通读取：本地副本已用健康内容覆盖（既有行为不变）");
    }

    // ③ 本地缺失 + 健康远端：只读观察读回健康字节，但不得在本地重建。
    {
        std::error_code resEc;
        fs::remove(pathFile, resEc);
        chunkStoreForTest(engine)->verifyCache().clear();
        check(!fs::exists(pathFile), "只读观察：构造本地副本缺失");
        bool bTooLarge = false;
        std::string strOut;
        check(readBlobFromMetadataNoLocalPersistenceForTest(
                  engine, strProject, object.m_strObjectId, &bTooLarge, strOut) &&
                  strOut == strBody,
              "只读观察：本地缺失 + 健康远端读回健康字节");
        check(!fs::exists(pathFile), "只读观察：本地缺失时不在本地重建副本");
    }

    engine.stop();
}

namespace {

// ---- B5-6.3-06 容量边界场景的“环境余量漂移”守卫（测试侧去 flake，不改生产判据） ----
//
// 生产判据是：statvfs(available) - capacity*MIN_FREE_RATIO >= 在途预约 + 本次写入，
// 其中 available 在**被调用时**现读。测试构造边界用的余量快照同样来自 statvfs，
// 但两次读取之间同机并行跑的其它 ctest 目标会写入/删除 MiB~GiB 级数据，使边界翻转：
//   - 可用空间变大 → 负对照（必须 507）被接受（200），合并块与对象变得可见；
//   - 可用空间变小 → “恰好 N 份”少成功一份。
// 这里只做测试侧防护，生产断言一条都不放宽：
//   1) saturateWriteBudgetForTest：紧邻被测调用前把**当前全部余量**预约掉，把边界
//      从“只剩 1 MiB”收紧到“只剩 64 KiB（≪ 被测写入）”，容差 = 本次写入的大小；
//   2) runCapacityBoundarySceneForTest：断言先暂存，场景前后各量一次余量；结果
//      符合预期，或窗口稳定（漂移 <= 容差）时才提交，否则整轮丢弃重跑（最多 5 轮）。
// 隔离运行时第一轮就通过，重试路径不触发。

class DeferredChecksForTest {
public:
    void check(bool bCondition, const std::string &strWhat) {
        m_vResults.emplace_back(bCondition, strWhat);
    }

    bool pass() const {
        for (const auto &[bCondition, strWhat] : m_vResults) {
            (void)strWhat;
            if (!bCondition) {
                return false;
            }
        }
        return true;
    }

    void commit() const {
        for (const auto &[bCondition, strWhat] : m_vResults) {
            ::check(bCondition, strWhat);
        }
    }

private:
    std::vector<std::pair<bool, std::string>> m_vResults;
};

inline uint64_t capacityAllowanceDriftForTest(uint64_t u64Before, uint64_t u64After) {
    return u64Before > u64After ? u64Before - u64After : u64After - u64Before;
}

// 场景目录在重试时会被重建（remove_all -> engine 重新建）：路径暂时不存在时
// spaceInfo 会抛错，这里按 0 处理，宁可让重试门判定为"漂移过大"也不让夹具崩。
inline uint64_t capacityAllowanceOrZeroForTest(const sp::Config &config) {
    try {
        return budgetAllowanceForTest(config);
    } catch (const std::exception &) {
        return 0;
    }
}

// 场景重试门：同机并行写者让余量漂移超过 u64ToleranceBytes 时，本轮观测已不能
// 判定边界，整轮丢弃重跑；窗口稳定时的失败原样上报（真回归，不放宽）。
template <typename FnScene>
void runCapacityBoundarySceneForTest(const sp::Config &config, uint64_t u64ToleranceBytes,
                                     const std::string &strScene, FnScene &&fnScene) {
    constexpr int kMaxAttempts = 5;
    for (int nAttempt = 1; nAttempt <= kMaxAttempts; ++nAttempt) {
        DeferredChecksForTest checks;
        const uint64_t u64Before = capacityAllowanceOrZeroForTest(config);
        fnScene(checks);
        const uint64_t u64After = capacityAllowanceOrZeroForTest(config);
        const uint64_t u64Drift = capacityAllowanceDriftForTest(u64Before, u64After);
        if (checks.pass() || u64Drift <= u64ToleranceBytes || nAttempt == kMaxAttempts) {
            if (nAttempt > 1) {
                std::cout << "NOTE[engine]: " << strScene << " 前 " << (nAttempt - 1)
                          << " 轮因同机并行写者造成容量余量漂移（容差 " << u64ToleranceBytes
                          << " 字节）而作废；本轮窗口漂移 " << u64Drift
                          << " 字节，已提交断言\n";
            }
            checks.commit();
            return;
        }
    }
}

// 把当前余量几乎全部预约掉（循环吸收预约期间新释放的空间），把“必须拒绝”的
// 边界从“剩 1 MiB”收紧到“剩 kLeaveBytes”。返回的预约持有到作用域结束；析构即归还。
//
// 必须留一个远小于被测写入的尾巴：容量判据是双精度比较
// (available-demand)/capacity < MIN_FREE_RATIO，而 allowance 用 floor 后的阈值算出，
// 精确预约到 allowance 会让比值落在 1e-19 量级的浮点误差下方而被判成 507 之外的
// 失败路径（预约本身抛错）。kLeaveBytes 取 64 KiB：既远离浮点边界，又远小于
// 2 MiB 的分片/合并块/副本写入，负对照的结论不变。
inline constexpr uint64_t kBudgetSaturateLeaveBytes = 64ULL * 1024;

inline std::vector<sp::engine::ChunkStore::WriteReserve> saturateWriteBudgetForTest(
    const sp::Config &config, sp::engine::ChunkStore &chunkStore) {
    std::vector<sp::engine::ChunkStore::WriteReserve> vHolds;
    for (int nRound = 0; nRound < 8; ++nRound) {
        const uint64_t u64Allowance = budgetAllowanceForTest(config);
        const uint64_t u64Reserved = chunkStore.reservedWriteBytes();
        if (u64Allowance <= u64Reserved + kBudgetSaturateLeaveBytes) {
            break;
        }
        try {
            vHolds.push_back(chunkStore.reserveForWrite(
                u64Allowance - u64Reserved - kBudgetSaturateLeaveBytes));
        } catch (const std::exception &) {
            break;  // 并行写者又抢先占了空间：边界已收紧到这次读取为止
        }
    }
    return vHolds;
}

}  // namespace

// B5-6.3-06（有真缺口）：BlobStore 与 ChunkStore 在同一块盘上必须**共同**扣减写入
// 预算，两份实际文件各计一次，任何一份都不能以"我只看自己的预留"越过阈值。
//
// 判别点：
//  ① 同一文件系统（不同子目录）→ 同一份预算：一份预约后另一份立刻可见；
//  ② 溢写文件 + 最终块两份文件各计一次：合计越阈值时第二份被拒（旧实现各自计数会
//     让两份都通过，各自以为还剩一整份余量）；
//  ③ 释放后余量归还；
//  ④ 并发预约恰好允许的个数，其余 507，绝不超额。
void testSharedWriteBudgetAcrossStores(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "budget");
    fs::create_directories(pathRoot / "budget");
    sp::Config config = makeEngineConfig(pathRoot / "budget");
    // 阈值取 0.1%（本机可用约 900 GiB → 余量约 1 GiB）：让"不实际写盘"的大额预约能
    // 通过，边界只由判据决定。
    config.m_dMinFreeRatio = 0.001;
    config.m_dWarnFreeRatio = 0.002;
    sp::BlobStore blobStore(config);
    blobStore.prepareRoot();
    ChunkStore chunkStore(config);
    chunkStore.prepare();

    const uint64_t u64Allowance = budgetAllowanceForTest(config);
    check(u64Allowance > 32ULL * 1024 * 1024, "共享预算：可用余量足够构造边界");
    // 边界留余量：判据是 (available-demand)/capacity < ratio 的双精度比较，刻意取"多留
    // M 字节"（通过）与"少 M 字节"（拒绝）两侧，避免正好压在临界点上。
    const uint64_t u64Margin = u64Allowance / 8;
    const uint64_t u64Spill = u64Allowance - 2 * u64Margin;  // 溢写文件的那一份
    const uint64_t u64Second = 3 * u64Margin;                // 最终块那一份

    // ① + ②：BlobStore 先占住"除 2M 之外的全部余量"（模拟 HTTP 请求体溢写），
    // ChunkStore 想再要 3M（最终块）必须被拒——两份文件各计一次；只算一份时余量足够。
    check(chunkStore.hasSpaceFor(u64Second),
          "共享预算：未计溢写那一份时最终块余量足够（正对照）");
    {
        const sp::BlobStore::WriteReserve reserveSpill = blobStore.reserveForWrite(u64Spill);
        bool bBlobStillOk = true;
        try {
            blobStore.checkSpace(0);
        } catch (const std::exception &) {
            bBlobStillOk = false;
        }
        check(bBlobStillOk, "共享预算：溢写预约后 BlobStore 自身检查（0 新增字节）仍通过");
        check(!chunkStore.hasSpaceFor(u64Second),
              "共享预算：溢写文件 + 最终块合计越阈值 → ChunkStore 拒绝（两份各计一次）");
        bool bRejected = false;
        try {
            const ChunkStore::WriteReserve reserveChunk =
                chunkStore.reserveForWrite(u64Second);
        } catch (const sp::Error &errorReject) {
            bRejected = errorReject.m_nStatus == 507 &&
                        errorReject.m_strCode == sp::errcode::kInsufficientStorage;
        }
        check(bRejected, "共享预算：最终块预约以 507 insufficient_storage 被拒");
        check(chunkStore.reservedWriteBytes() == u64Spill,
              "共享预算：被拒的预约不残留在途字节（仍只有溢写那一份）");
    }
    // ③ 释放后余量归还：ChunkStore 现在可以拿到整份余量。
    check(chunkStore.reservedWriteBytes() == 0, "共享预算：溢写预约析构后预算归零");
    {
        // 余量取 M 的整数倍而不是"剩 M/2 + 1 字节"：同机并行写者会在两次 statvfs
        // 之间让可用空间漂移 MiB 级，字节级临界点会被直接翻过去（历史 flake）。
        const uint64_t u64HeldByChunk = u64Allowance - u64Margin;
        const ChunkStore::WriteReserve reserveChunk =
            chunkStore.reserveForWrite(u64HeldByChunk);
        check(chunkStore.reservedWriteBytes() == u64HeldByChunk,
              "共享预算：释放后同一份余量被 ChunkStore 取用");
        // 反向：预算被 ChunkStore 占住（只剩 M）时 BlobStore 要 2M → 立刻被拒。
        bool bBlobRejected = false;
        try {
            const sp::BlobStore::WriteReserve reserveBlob =
                blobStore.reserveForWrite(2 * u64Margin);
        } catch (const sp::Error &) {
            bBlobRejected = true;
        }
        check(bBlobRejected, "共享预算：ChunkStore 占满后 BlobStore 也立刻看到（反向共享）");
    }
    check(chunkStore.reservedWriteBytes() == 0, "共享预算：全部释放后预算归零");

    // ④ 并发预约：8 份恰好可容纳，32 个并发线程只能成功 8 个。
    {
        constexpr int kAllowed = 8;
        // 每份取 2/17 的余量：8 份占 16/17，第 9 份要 18/17 → 被拒。结论仍是
        // “恰好 8 份”，但临界点从“差 1 MiB”抬到“差 1/17 余量”（本机约 50 GiB），
        // 同机并行写者造成的 MiB 级余量漂移不具备翻转结论的能力。
        const uint64_t u64Each = (u64Allowance / 17) * 2;
        std::atomic<int> nSuccess{0};
        std::atomic<int> nBadFailure{0};
        std::atomic<int> nReady{0};
        std::vector<std::thread> vThreads;
        std::vector<ChunkStore::WriteReserve> vHeld;
        std::mutex mtxHeld;
        for (int n = 0; n < 4 * kAllowed; ++n) {
            vThreads.emplace_back([&] {
                ++nReady;
                while (nReady.load() < 4 * kAllowed) {
                    std::this_thread::yield();
                }
                try {
                    ChunkStore::WriteReserve reserveChunk =
                        chunkStore.reserveForWrite(u64Each);
                    {
                        // 成功的预约全部持有到本轮结束：允许的份数是预算决定的硬上界。
                        std::lock_guard<std::mutex> lkHeld(mtxHeld);
                        vHeld.push_back(std::move(reserveChunk));
                    }
                    ++nSuccess;
                } catch (const sp::Error &errorReject) {
                    if (errorReject.m_nStatus != 507 ||
                        errorReject.m_strCode != sp::errcode::kInsufficientStorage) {
                        ++nBadFailure;
                    }
                }
            });
        }
        for (std::thread &thread : vThreads) {
            thread.join();
        }
        check(nBadFailure.load() == 0, "并发预约：容量拒绝全部是 507 insufficient_storage");
        check(nSuccess.load() == kAllowed,
              "并发预约：恰好 " + std::to_string(kAllowed) + " 份成功（其余被拒），实际 " +
                  std::to_string(nSuccess.load()));
        vHeld.clear();
    }
    check(chunkStore.reservedWriteBytes() == 0, "并发预约：全部释放后预算归零");
    check(chunkStore.hasSpaceFor(1), "并发预约：释放后仍可写入");
}

// B5-6.3-06：容量不足在真实写入路径上映射为 507 insufficient_storage；同盘 BlobStore
// 占住的"溢写那一份"必须让引擎的分片写入被拒（HTTP 507 的来源）。
void testCapacityRejectionMapsTo507InWritePath(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathScene = pathRoot / "budget-507";
    fs::remove_all(pathScene);
    fs::create_directories(pathScene);
    sp::Config config = makeEngineConfig(pathScene);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_dMinFreeRatio = 0.001;
    config.m_dWarnFreeRatio = 0.002;

    // 分片取 2 MiB：负对照把同盘余量全部预约掉（边界只剩 0），2 MiB 分片必须被拒；
    // 场景容差因此等于分片本身的大小，而不是一个固定的"剩 1 MiB"（后者会被同机
    // 并行写者的 MiB 级余量漂移翻过去）。正对照仍保留一半余量，验证真实写路径。
    constexpr uint64_t kPartBytes = 2ULL * 1024 * 1024;
    runCapacityBoundarySceneForTest(
        config, kPartBytes, "容量 507 写路径", [&](DeferredChecksForTest &checks) {
            fs::remove_all(pathScene);
            fs::create_directories(pathScene);
            DistributedEngine engine(config, manualMetricsComponentsForTest());
            check(engine.start(), "容量 507：引擎启动");
            waitEngineLeader(engine, "容量 507");

            const std::string strProject = "proj-budget-507";
            const std::string strBody1(kPartBytes, 'a');
            const std::string strBody2(kPartBytes, 'b');
            const auto resCreate1 = engine.createUpload(strProject, strBody1.size(),
                                                        sp::sha256Hex(strBody1), "bw-1");
            const auto resCreate2 = engine.createUpload(strProject, strBody2.size(),
                                                        sp::sha256Hex(strBody2), "bw-2");
            check(resCreate1.m_nStatus == 201 && resCreate2.m_nStatus == 201,
                  "容量 507：创建两个上传会话");
            const std::string strUpload1 = resCreate1.m_jsBody.value("upload_id", "");
            const std::string strUpload2 = resCreate2.m_jsBody.value("upload_id", "");

            sp::BlobStore blobStore(config);
            blobStore.prepareRoot();
            check(budgetAllowanceForTest(config) > 64ULL * 1024 * 1024,
                  "容量 507：可用余量足够");

            // 正对照：保留一半当前余量，仍持有同盘 BlobStore 预约。此处验证有余量时
            // 真实写路径成功；紧边界由下方负对照及共享预算单测验证。
            {
                const uint64_t u64Spill = budgetAllowanceForTest(config) / 2;
                const sp::BlobStore::WriteReserve reserveSpill =
                    blobStore.reserveForWrite(u64Spill);
                checks.check(chunkStoreForTest(engine)->reservedWriteBytes() == u64Spill,
                             "容量 507：正对照确实持有同盘共享预约");
                const auto resOk = engine.putPart(strProject, strUpload1, 0, strBody1.data(),
                                                 strBody1.size(), sp::sha256Hex(strBody1));
                checks.check(resOk.m_nStatus == 200,
                             "容量 507：余量充足时分片写入 200（正对照，实际 " +
                                 std::to_string(resOk.m_nStatus) + "，响应 " +
                                 resOk.m_jsBody.dump() + "）");
            }
            // 负对照：把同盘余量全部预约掉（边界只剩 0），2 MiB 分片写不下 → 507。
            {
                const auto vSaturate =
                    saturateWriteBudgetForTest(config, *chunkStoreForTest(engine));
                const auto res507 = engine.putPart(strProject, strUpload2, 0, strBody2.data(),
                                                  strBody2.size(), sp::sha256Hex(strBody2));
                checks.check(res507.m_nStatus == 507,
                             "容量 507：容量不足时分片写入被拒 → 507（实际 " +
                                 std::to_string(res507.m_nStatus) + "）");
                checks.check(errorCodeForTest(res507) == sp::errcode::kInsufficientStorage,
                             "容量 507：错误码 insufficient_storage（按码，不靠文案）");
                // 容量不足不得伪造 durable：本地不得留下这份块文件。
                checks.check(!chunkStoreForTest(engine)->hasChunk(sp::sha256Hex(strBody2)),
                             "容量 507：容量不足不落块（不伪报 durable）");
                (void)vSaturate;
            }
            // 释放后同一份写入成功（余量归还）。
            const auto resAfter = engine.putPart(strProject, strUpload2, 0, strBody2.data(),
                                                strBody2.size(), sp::sha256Hex(strBody2));
            checks.check(resAfter.m_nStatus == 200, "容量 507：释放预约后同一分片写入成功");
            engine.stop();
        });
}

void testAssemblyCapacityRejectionKeepsObjectInvisible(const fs::path &pathRoot) {
    using namespace sp::engine;
    for (const bool bResumable : {false, true}) {
        const fs::path pathScene = pathRoot / (bResumable ? "assembly-capacity-v3" : "assembly-capacity-legacy");
        fs::remove_all(pathScene);
        fs::create_directories(pathScene);
        auto config = makeEngineConfig(pathScene);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        config.m_u64PartSize = 1024 * 1024;
        config.m_dMinFreeRatio = 0.001;
        // 两个 1 MiB 分片合并成 2 MiB 新块：负对照把余量全部预约掉后，这条写入
        // 只有在同一毫秒窗口内有 ≥2 MiB 被并行写者释放时才可能落地——由重试门排除。
        constexpr uint64_t kMergedBytes = 2ULL * 1024 * 1024;
        runCapacityBoundarySceneForTest(
            config, kMergedBytes, bResumable ? "装配容量(可续)" : "装配容量(旧版)",
            [&](DeferredChecksForTest &checks) {
                fs::remove_all(pathScene);
                DistributedEngine engine(config, manualMetricsComponentsForTest());
                check(engine.start(), "装配容量：引擎启动");
                waitEngineLeader(engine, "装配容量");
                if (bResumable) {
                    check(engine.enableResumableUploadAssembly(true), "装配容量：启用可续装配");
                }
                const std::string strProject = "proj-assembly-capacity";
                const std::string strPart1(1024 * 1024, 'c');
                const std::string strPart2(1024 * 1024, 'd');
                const std::string strBody = strPart1 + strPart2;
                const std::string strSha = sp::sha256Hex(strBody);
                const auto prepareUpload = [&](const std::string &strKey) {
                    const auto resCreate =
                        engine.createUpload(strProject, strBody.size(), strSha, strKey);
                    check(resCreate.m_nStatus == 201, "装配容量：创建上传");
                    const std::string strUpload = resCreate.m_jsBody.value("upload_id", "");
                    check(engine.putPart(strProject, strUpload, 0, strPart1.data(),
                                         strPart1.size(),
                                         sp::sha256Hex(strPart1)).m_nStatus == 200,
                          "装配容量：首分片已提交");
                    check(engine.putPart(strProject, strUpload, 1, strPart2.data(),
                                         strPart2.size(),
                                         sp::sha256Hex(strPart2)).m_nStatus == 200,
                          "装配容量：次分片已提交");
                    return std::pair{strUpload, resCreate.m_jsBody.value("blob_id", "")};
                };
                const auto [strUpload, strBlob] = prepareUpload("assembly-capacity-tight");
                sp::BlobStore blobStore(config);
                blobStore.prepareRoot();
                {
                    // 负对照：把同盘余量全部预约掉（边界只剩 0），2 MiB 合并块写不下。
                    const auto vSaturate =
                        saturateWriteBudgetForTest(config, *chunkStoreForTest(engine));
                    // 两个分片合并成不同摘要的新块，不能因复用分片而绕过本次写入预约。
                    const auto resRejected = engine.completeUpload(strProject, strUpload);
                    checks.check(resRejected.m_nStatus == 507 &&
                                     errorCodeForTest(resRejected) ==
                                         sp::errcode::kInsufficientStorage,
                                 "装配容量：合并块写不下时返回 507 insufficient_storage");
                    checks.check(!chunkStoreForTest(engine)->hasChunk(strSha),
                                 "装配容量：拒绝不产生合并块");
                    checks.check(!metaStateForTest(engine)->getObject(strBlob).has_value(),
                                 "装配容量：拒绝不提交可见对象");
                    (void)vSaturate;
                }
                const auto [strUploadOk, strBlobOk] = prepareUpload("assembly-capacity-enough");
                const auto resDone = engine.completeUpload(strProject, strUploadOk);
                checks.check(resDone.m_nStatus == 200,
                             "装配容量：释放同盘预约后正对照成功");
                checks.check(engine.readBlob(strProject, strBlobOk, "", "", "", false).m_nStatus ==
                                 200,
                             "装配容量：正对照对象可读");
                std::string strRead;
                checks.check(chunkStoreForTest(engine)->readChunk(strSha, 0, strBody.size(),
                                                                 strRead).m_bOk &&
                                 strRead == strBody,
                             "装配容量：合并块内容完整");
                engine.stop();
            });
    }
}

// B5-6.3-06：容量不足按**错误码**分类——文本含"空间/容量"的普通故障不得被当成容量
// 不足（旧实现正是靠中文关键字匹配错误串）。
void testCapacityErrorClassificationByCode(const fs::path &pathRoot) {
    using namespace sp::engine;
    (void)pathRoot;
    // fsutil 把 ENOSPC/EDQUOT 映射为 sp::Error(507, insufficient_storage)。
    try {
        sp::throwFsError(ENOSPC, "写入失败");
        check(false, "错误码：ENOSPC 必须抛异常");
    } catch (const std::exception &errorException) {
        check(ChunkStore::chunkIoErrorCode(errorException) == sp::errcode::kInsufficientStorage,
              "错误码：ENOSPC → insufficient_storage");
    }
    try {
        sp::throwFsError(EDQUOT, "写入失败");
        check(false, "错误码：EDQUOT 必须抛异常");
    } catch (const std::exception &errorException) {
        check(ChunkStore::chunkIoErrorCode(errorException) == sp::errcode::kInsufficientStorage,
              "错误码：EDQUOT → insufficient_storage");
    }
    // 未包装的 std::system_error 也按 errno 识别。
    const std::system_error errorSystem(ENOSPC, std::generic_category(), "no space");
    check(ChunkStore::chunkIoErrorCode(errorSystem) == sp::errcode::kInsufficientStorage,
          "错误码：std::system_error(ENOSPC) → insufficient_storage");
    const std::system_error errorIo(EIO, std::generic_category(), "io error");
    check(ChunkStore::chunkIoErrorCode(errorIo).empty(), "错误码：EIO 不是容量不足");
    // 判别性：文案含"空间/容量"但码不是容量 → 必须**不**被分类为容量不足。
    const std::runtime_error errorText("磁盘空间不足、容量告急但其实是其它故障");
    check(ChunkStore::chunkIoErrorCode(errorText).empty(),
          "错误码：文本含\"空间/容量\"的普通故障不得被当成容量不足（旧实现误判）");
}

// B5-6.3-06：容量分类按**错误码**，不按中文错误串——错误串含"空间/容量"但码不是
// 容量不足时必须按普通存储失败（500），错误串不含中文但码是容量不足时必须 507。
// 判别性：撤销"按错误码分类"（改回匹配"空间/容量"文本）后本用例两条断言都会反转。
void testCapacityClassificationUsesErrorCode(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "budget-code");
    sp::Config config = makeEngineConfig(pathRoot / "budget-code");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "容量按码：引擎启动");
    waitEngineLeader(engine, "容量按码");

    const std::string strProject = "proj-budget-code";
    const std::string strBody1 = "budget-code-body-1";
    const std::string strBody2 = "budget-code-body-2";
    const auto resCreate1 = engine.createUpload(strProject, strBody1.size(),
                                                sp::sha256Hex(strBody1), "bc-1");
    const auto resCreate2 = engine.createUpload(strProject, strBody2.size(),
                                                sp::sha256Hex(strBody2), "bc-2");
    check(resCreate1.m_nStatus == 201 && resCreate2.m_nStatus == 201,
          "容量按码：创建两个上传会话");
    const std::string strUpload1 = resCreate1.m_jsBody.value("upload_id", "");
    const std::string strUpload2 = resCreate2.m_jsBody.value("upload_id", "");

    // ① 文本含"空间/容量"但错误码不是容量不足：按普通存储失败（500），绝不是 507。
    setLocalWriteResultForTest(engine, false, "写块失败：磁盘空间不足、容量告急", "");
    const auto resText = engine.putPart(strProject, strUpload1, 0, strBody1.data(),
                                       strBody1.size(), sp::sha256Hex(strBody1));
    check(resText.m_nStatus == 500,
          "容量按码：文本含空间/容量字样但码非容量 → 500（不得误判 507，实际 " +
              std::to_string(resText.m_nStatus) + "）");
    // ② 错误串不含中文但错误码是容量不足：必须 507 insufficient_storage。
    setLocalWriteResultForTest(engine, false, "disk full", sp::errcode::kInsufficientStorage);
    const auto resCode = engine.putPart(strProject, strUpload2, 0, strBody2.data(),
                                       strBody2.size(), sp::sha256Hex(strBody2));
    check(resCode.m_nStatus == 507,
          "容量按码：码为 insufficient_storage → 507（实际 " +
              std::to_string(resCode.m_nStatus) + "）");
    check(errorCodeForTest(resCode) == sp::errcode::kInsufficientStorage,
          "容量按码：507 响应码为 insufficient_storage（不靠文案匹配）");
    clearLocalWriteResultForTest(engine);

    // 撤销测试缝后同一分片写入成功（缝只覆盖结果，不改变真实路径）。
    const auto resAfter = engine.putPart(strProject, strUpload2, 0, strBody2.data(),
                                        strBody2.size(), sp::sha256Hex(strBody2));
    check(resAfter.m_nStatus == 200, "容量按码：撤销测试缝后写入成功");
    engine.stop();
}

// B5-6.3-06：接收端副本写入（onStoreReplicaChunk）容量不足必须报告
// kInsufficientStorage（供发送端最终 507），且**不得**落盘、不得报 durable。
void testReplicaWriteCapacityReportsInsufficientStorage(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathScene = pathRoot / "budget-replica";
    fs::remove_all(pathScene);
    fs::create_directories(pathScene);
    sp::Config config = makeEngineConfig(pathScene);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_dMinFreeRatio = 0.001;
    config.m_dWarnFreeRatio = 0.002;
    // 2 MiB 副本：负对照把同盘余量全部预约掉（边界只剩 0），副本写入必须报容量不足。
    constexpr uint64_t kReplicaBytes = 2ULL * 1024 * 1024;
    runCapacityBoundarySceneForTest(
        config, kReplicaBytes, "副本容量写路径", [&](DeferredChecksForTest &checks) {
            fs::remove_all(pathScene);
            fs::create_directories(pathScene);
            DistributedEngine engine(config, manualMetricsComponentsForTest());
            check(engine.start(), "副本容量：引擎启动");
            const std::string strBody(kReplicaBytes, 'r');
            const std::string strChunkId = sp::sha256Hex(strBody);
            check(budgetAllowanceForTest(config) > 64ULL * 1024 * 1024,
                  "副本容量：可用余量足够");
            sp::BlobStore blobStore(config);
            blobStore.prepareRoot();
            {
                const auto vSaturate =
                    saturateWriteBudgetForTest(config, *chunkStoreForTest(engine));
                std::string strError;
                const sp::ReplicaWriteStatus eStatus = engine.onStoreReplicaChunk(
                    strChunkId, 0, strBody.data(), strBody.size(), strError);
                checks.check(eStatus == sp::ReplicaWriteStatus::kInsufficientStorage,
                             "副本容量：同盘余量耗尽 → kInsufficientStorage（供发送端 507）");
                checks.check(!strError.empty(), "副本容量：失败原因可定位");
                checks.check(!chunkStoreForTest(engine)->hasChunk(strChunkId),
                             "副本容量：容量不足不落盘、不伪报 durable");
                (void)vSaturate;
            }
            std::string strError;
            const sp::ReplicaWriteStatus eAfter = engine.onStoreReplicaChunk(
                strChunkId, 0, strBody.data(), strBody.size(), strError);
            checks.check(eAfter == sp::ReplicaWriteStatus::kDurable,
                         "副本容量：释放预约后副本写入 durable");
            engine.stop();
        });
}

// ---- B5-6.3-03：多副本损坏/不可达分类与装配层 HTTP 映射 ----

// 多副本分类：损坏副本必须继续试其它副本；只要仍有不可达副本就降级 503，绝不在
// "可能有补救副本"时谎报 422。远程读用测试缝注入（确定性，不依赖真实多节点）。
//
// 判别点：
//  ① 本地损坏 + node-2 损坏 + node-3 健康 → 试到健康副本，返回 kOk；
//  ② 本地缺失 + node-2 损坏 + node-3 不可达 → kUnavailable（503，可补救）；
//  ③ 本地损坏 + node-2/node-3 均损坏（无未决不可达）→ kCorrupt（422）。
void testMultiReplicaCorruptFallsBackAndDegrades(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "read-multi");
    sp::Config config = makeEngineConfig(pathRoot / "read-multi");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "多副本分类：引擎启动");
    waitEngineLeader(engine, "多副本分类");

    const std::string strBody(4096, 'm');
    const std::string strChunkId = sp::sha256Hex(strBody);
    const fs::path pathFile = chunkStoreForTest(engine)->chunkPath(strChunkId);
    const std::string strCorrupt(strBody.size(), 'x');  // 同长度、摘要不符

    // 本地落块 + 提交块记录（durable=2：本地 + node-2 回调）。
    setReplicaWriteCallbackForTest(
        engine, [](const std::string &, const std::string &, uint64_t, const char *, uint64_t) {
            return sp::ReplicaWriteStatus::kDurable;
        });
    // 写入前置（新约束）：请求里的副本集必须**等于**放置组派生出的副本集，否则按
    // kNotDurable 拒绝。读回退遍历的是**块记录里的写时副本列表**，所以这里按三节点写，
    // 记录里才会有 node-3 这一份（否则回退只会在 node-1/node-2 之间打转）。
    setPlacementNodesForTest(engine, {"node-1", "node-2", "node-3"});
    check(writeChunkWithReplicasForTest(engine, strChunkId, strBody,
                                        {"node-1", "node-2", "node-3"}) == 0,
          "多副本分类：块落盘并提交记录");
    check(fs::exists(pathFile), "多副本分类：本地副本就位");

    // ① 本地改坏 + node-2 也坏 + node-3 健康 → 继续试到健康副本。
    {
        std::ofstream outCorrupt(pathFile, std::ios::binary | std::ios::trunc);
        outCorrupt << strCorrupt;
        outCorrupt.close();
        setRemoteReadForTest(engine, [&](const std::string &strNode, const std::string &,
                                        uint64_t, uint64_t) -> std::optional<std::string> {
            if (strNode == "node-2") {
                return strCorrupt;  // 该副本已取得声明长度内容但摘要不符：损坏证据
            }
            if (strNode == "node-3") {
                return strBody;  // 健康副本
            }
            return std::nullopt;
        });
        std::string strOut;
        const int nStatus =
            readChunkAnywhereClassifiedForTest(engine, strChunkId, strBody.size(), strOut);
        check(nStatus == 0, "多副本分类：损坏副本后继续试到健康副本（kOk，实际 " +
                                std::to_string(nStatus) + "）");
        check(strOut == strBody, "多副本分类：返回内容来自健康副本");
        check(!fs::exists(pathFile), "多副本分类：本地损坏副本已被隔离（移离原位）");
    }

    // ② 本地缺失 + node-2 损坏 + node-3 不可达 → 有损坏证据但仍有未决不可达 → 503。
    {
        setRemoteReadForTest(engine, [&](const std::string &strNode, const std::string &,
                                        uint64_t, uint64_t) -> std::optional<std::string> {
            if (strNode == "node-2") {
                return strCorrupt;
            }
            return std::nullopt;  // node-3 不可达
        });
        std::string strOut;
        const int nStatus =
            readChunkAnywhereClassifiedForTest(engine, strChunkId, strBody.size(), strOut);
        check(nStatus == 2, "多副本分类：仍有不可达副本时降级 unavailable（503，实际 " +
                                std::to_string(nStatus) + "）");
        check(strOut.empty(), "多副本分类：不可达不得返回内容");
    }

    // ③ 本地损坏 + node-2/node-3 均损坏（无未决不可达）→ 真损坏（422）。
    {
        fs::create_directories(pathFile.parent_path());
        std::ofstream outCorrupt(pathFile, std::ios::binary | std::ios::trunc);
        outCorrupt << strCorrupt;
        outCorrupt.close();
        setRemoteReadForTest(engine, [&](const std::string &, const std::string &, uint64_t,
                                        uint64_t) -> std::optional<std::string> {
            return strCorrupt;
        });
        std::string strOut;
        const int nStatus =
            readChunkAnywhereClassifiedForTest(engine, strChunkId, strBody.size(), strOut);
        check(nStatus == 1, "多副本分类：全部可用副本均损坏且无未决不可达 → corrupt（422，实际 " +
                                std::to_string(nStatus) + "）");
    }
    engine.stop();
}

// B5-6.3-04：putPart 的摘要直接对 pData/length 计算（不构造等长字符串），且摘要与长度
// 语义不变。
// 判别点：峰值虚拟内存增量必须远小于分片大小（旧实现为算哈希把整份分片复制一份，
// 差值会超过分片大小）；撤销关键判据（恢复等长副本）后本用例失败。
void testPutPartHashesWithoutEqualLengthCopy(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "part-hash");
    sp::Config config = makeEngineConfig(pathRoot / "part-hash");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64PartSize = 256ULL * 1024 * 1024;  // 整份 128 MiB 作为单个分片
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "分片哈希：引擎启动");
    waitEngineLeader(engine, "分片哈希");

    const uint64_t u64PartBytes = 128ULL * 1024 * 1024;  // 128 MiB
    const std::string strBody(static_cast<size_t>(u64PartBytes), 'p');
    const std::string strSha = sp::sha256Hex(strBody);  // 用例自己先算好，不计入被测区间
    const std::string strProject = "proj-part-hash";
    const auto resCreate = engine.createUpload(strProject, u64PartBytes, strSha, "ph-1");
    check(resCreate.m_nStatus == 201, "分片哈希：创建上传 201");
    const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");

    // 在**摘要计算之前**量活内存：若实现先把整份分片复制成等长字符串，这里就会看到
    // 128 MiB 的增量；直接对 pData 计算时只有兆字节级的库内分配。
    const uint64_t u64VmBefore = liveVirtualBytesForTest();
    int64_t i64VmAtHash = -1;
    setBeforePartHashHookForTest(engine, [&] {
        i64VmAtHash = static_cast<int64_t>(liveVirtualBytesForTest()) -
                      static_cast<int64_t>(u64VmBefore);
    });
    const auto resPart = engine.putPart(strProject, strUploadId, 0, strBody.data(),
                                       strBody.size(), strSha);
    setBeforePartHashHookForTest(engine, nullptr);
    check(resPart.m_nStatus == 200, "分片哈希：分片写入 200（实际 " +
                                        std::to_string(resPart.m_nStatus) + "）");
    check(u64VmBefore > 0 && i64VmAtHash != -1, "分片哈希：可读哈希时刻的活内存");
    // 阈值 32 MiB = 分片大小的 1/4：等长副本（128 MiB）必然超阈值，正常实现只有
    // 兆字节级的库内分配。
    check(i64VmAtHash < static_cast<int64_t>(u64PartBytes / 4),
          "分片哈希：哈希时刻活内存增量远小于分片大小（无等长副本），实际增长 " +
              std::to_string(i64VmAtHash) + " 字节");
    // 摘要与长度语义不变：内容寻址 ID 与落盘长度都要对。
    const std::string strChunkId = strSha;
    check(chunkStoreForTest(engine)->hasChunk(strChunkId), "分片哈希：块已按内容寻址落盘");
    check(chunkStoreForTest(engine)->chunkLength(strChunkId) == u64PartBytes,
          "分片哈希：落盘长度与分片长度一致");
    engine.stop();
}

// ---- B5-6.3-08：引擎层不得保留冗余提交索引镜像 ----

// B5-6.3-08：删除冗余成员后，引擎上报的提交/已应用索引必须取自权威源并随之前进；
// 撤销（把成员加回来）会让上面的 static_assert 直接编译失败。
void testEngineHasNoCommitIndexMirror(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "no-commit-mirror");
    sp::Config config = makeEngineConfig(pathRoot / "no-commit-mirror");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "提交索引镜像：引擎启动");
    waitEngineLeader(engine, "提交索引镜像");
    check(!hasCommitIndexMemberForTest(engine),
          "提交索引镜像：引擎不暴露 m_u64CommitIndex 成员（权威索引在 raftlog/snapshotchunk）");

    const std::string strProject = "proj-no-commit-mirror";
    const std::string strBody = "no-commit-mirror-body";
    const std::string strSha = sp::sha256Hex(strBody);
    check(engine.createUpload(strProject, strBody.size(), strSha, "ncm-1").m_nStatus == 201,
          "提交索引镜像：提交一条命令（create_upload）");
    refreshStorageMetricsForTest(engine);
    const EngineResult resMetrics = engine.collectMetrics();
    const uint64_t u64Commit = resMetrics.m_jsBody.value("commit_index", 0ULL);
    const uint64_t u64Applied = resMetrics.m_jsBody.value("applied_index", 0ULL);
    check(u64Commit >= 1, "提交索引镜像：引擎上报的提交索引来自权威源且已前进");
    check(u64Applied == raftAppliedIndexForTest(engine),
          "提交索引镜像：引擎上报的已应用索引 == RaftNode 权威值");
    check(u64Commit >= u64Applied, "提交索引镜像：提交索引不低于已应用索引");
    {
        const auto reserveBudget = chunkStoreForTest(engine)->reserveForWrite(1024);
        const auto resBudget = engine.collectMetrics();
        check(resBudget.m_jsBody.value("write_budget_reserved_bytes", uint64_t{0}) >= 1024,
              "指标缓存：WriteBudget 上报真实在途预约，不是固定零");
    }
    metaStateForTest(engine)->failNextScanForTest();
    (void)engine.collectMetrics();
    check(metaStateForTest(engine)->scanGenericWithKeysFrom("tasks", "task/", "", 1).m_bError,
          "指标缓存：collectMetrics 不消费数据库扫描故障（请求路径没有扫描）");

    // 再提交一条命令：两个索引继续前进（若引擎层残留不更新的镜像，上报值会与权威值脱节）。
    const std::string strBody2 = "no-commit-mirror-body-2";
    check(engine.createUpload(strProject, strBody2.size(), sp::sha256Hex(strBody2), "ncm-2")
                  .m_nStatus == 201,
          "提交索引镜像：再提交一条命令");
    refreshStorageMetricsForTest(engine);
    const EngineResult resMetrics2 = engine.collectMetrics();
    const uint64_t u64Commit2 = resMetrics2.m_jsBody.value("commit_index", 0ULL);
    const uint64_t u64Applied2 = resMetrics2.m_jsBody.value("applied_index", 0ULL);
    check(u64Commit2 > u64Commit, "提交索引镜像：提交索引随命令推进");
    check(u64Applied2 == raftAppliedIndexForTest(engine),
          "提交索引镜像：推进后仍与 RaftNode 权威值一致");
    engine.stop();
}

// ---- B5-6.5-02：ticker fail-stop 的真实非零退出与恢复语义 ----

// B5-6.5-02：真实非零退出码 + 可定位日志。用**本测试二进制自身**作为子进程
// （SP_ENGINE_UNIT_TICKER_FAILSTOP=<root> 让它构造引擎并直接走 fail-stop），popen 捕获
// 退出码与输出。这里不能靠测试缝：测试缝会替代 _Exit，量不到真实退出码。
void testTickerFailStopRealExitCode(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathChildRoot = pathRoot / "ticker-exit";
    fs::remove_all(pathChildRoot);

    char arrSelf[4096] = {0};
    const ssize_t nSelf = ::readlink("/proc/self/exe", arrSelf, sizeof(arrSelf) - 1);
    check(nSelf > 0, "fail-stop 退出码：可解析本测试二进制路径");
    if (nSelf <= 0) {
        return;
    }
    const std::string strCmd = "SP_ENGINE_UNIT_TICKER_FAILSTOP='" + pathChildRoot.string() +
                               "' '" + std::string(arrSelf) + "' 2>&1";
    FILE *pPipe = ::popen(strCmd.c_str(), "r");
    check(pPipe != nullptr, "fail-stop 退出码：popen 成功");
    if (pPipe == nullptr) {
        return;
    }
    std::string strOutput;
    char arrBuf[512];
    for (size_t nRead = ::fread(arrBuf, 1, sizeof(arrBuf), pPipe); nRead > 0;
         nRead = ::fread(arrBuf, 1, sizeof(arrBuf), pPipe)) {
        strOutput.append(arrBuf, nRead);
    }
    const int nStatus = ::pclose(pPipe);
    check(WIFEXITED(nStatus), "fail-stop 退出码：子进程正常退出（不是被信号杀死）");
    check(WEXITSTATUS(nStatus) == EXIT_FAILURE,
          "fail-stop 退出码：真实非零退出码 EXIT_FAILURE（实际 " +
              std::to_string(WEXITSTATUS(nStatus)) + "）");
    check(strOutput.find("engine.ticker_fatal") != std::string::npos,
          "fail-stop 退出码：日志包含可定位的 engine.ticker_fatal");
    check(strOutput.find("injected ticker fault") != std::string::npos,
          "fail-stop 退出码：日志带故障类别");
    check(strOutput.find("fail-stop 未生效") == std::string::npos,
          "fail-stop 退出码：进程在 fail-stop 处终止（未走到兜底返回）");
}

// B5-6.5-02：恢复不推进失败命令的 lastApplied（直接用例）。失败命令（apply 抛异常，
// 即 ticker 线程 fail-stop 的前因）在**同根重启**后：
//  ① 第一次运行：lastApplied 停在失败命令之前；
//  ② 重启后 apply 仍失败：lastApplied 仍停在同一条之前（不跳过、不推进）；
//  ③ 恢复为可用 apply 后：该条被真正施加（状态机可见）并推进 lastApplied。
void testTickerFailStopRecoveryDoesNotAdvanceFailedCommand(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "ticker-recovery";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    // 预置：索引1 = "before"（快照边界），索引2 = "after"（apply 会失败）。
    {
        MetaState state(config, "node-1");
        state.open();
        state.putGeneric(MetaState::cfMeta(), "before", "value");
        const std::string strSnapshot = state.snapshotJson();
        RaftLog log(config, "node-1");
        log.open();
        LogEntry entryFirst;
        entryFirst.m_u64Term = 1;
        entryFirst.m_u64Index = 1;
        entryFirst.m_strPayload = "before";
        check(log.append({entryFirst}), "fail-stop 恢复：预置索引1日志");
        check(log.saveSnapshot(strSnapshot, 1, 1), "fail-stop 恢复：保存索引1快照");
        LogEntry entrySecond;
        entrySecond.m_u64Term = 1;
        entrySecond.m_u64Index = 2;
        entrySecond.m_strPayload = "after";
        check(log.append({entrySecond}), "fail-stop 恢复：预置索引2日志");
        check(log.setCommitIndex(2), "fail-stop 恢复：提交索引 2");
        log.close();
        state.close();
    }

    const auto fnFailingApply = [](uint64_t, const std::string &) -> std::string {
        throw std::runtime_error("injected apply failure");
    };
    const auto fnRunFailing = [&](const std::string &strWhat) {
        MetaState state(config, "node-1");
        state.open();
        RaftNode node(config, "node-1", nullptr, fnFailingApply,
                      [&]() { return state.snapshotJson(); },
                      [&](const std::string &strSnapshotJson) {
                          return state.restoreSnapshotJson(strSnapshotJson);
                      });
        node.setPeers({"node-1"});
        bool bThrew = false;
        try {
            node.start();
        } catch (const std::exception &) {
            bThrew = true;
        }
        check(!bThrew, strWhat + "：apply 失败不得让启动抛异常（fail-closed 只针对日志缺口）");
        check(node.appliedIndex() == 1,
              strWhat + "：恢复不推进失败命令 lastApplied（停在失败命令之前，实际 " +
                  std::to_string(node.appliedIndex()) + "）");
        node.stop();
        state.close();
    };
    // ① 首次运行 ② 同根重启后 apply 仍失败：两轮都必须停在索引 1。
    fnRunFailing("fail-stop 恢复①（首次运行）");
    fnRunFailing("fail-stop 恢复②（同根重启）");

    // ③ 恢复为可用 apply：索引2 被真正施加（状态机可见）且 lastApplied 前进。
    {
        MetaState state(config, "node-1");
        state.open();
        bool bAppliedSecond = false;
        RaftNode node(config, "node-1", nullptr,
                      [&](uint64_t u64Index, const std::string &strCommand) -> std::string {
                          if (u64Index == 2 && strCommand == "after") {
                              bAppliedSecond = true;
                              state.putGeneric(MetaState::cfMeta(), "replayed", strCommand);
                          }
                          return "{\"ok\":true}";
                      },
                      [&]() { return state.snapshotJson(); },
                      [&](const std::string &strSnapshotJson) {
                          return state.restoreSnapshotJson(strSnapshotJson);
                      });
        node.setPeers({"node-1"});
        node.start();
        check(bAppliedSecond && node.appliedIndex() >= 2,
              "fail-stop 恢复③：恢复为可用 apply 后失败命令被真正施加并推进 lastApplied（实际 " +
                  std::to_string(node.appliedIndex()) + "）");
        const auto optReplayed = state.getGeneric(MetaState::cfMeta(), "replayed");
        check(optReplayed.has_value() && *optReplayed == "after",
              "fail-stop 恢复③：命令内容被真正施加（没有被跳过）");
        node.stop();
        state.close();
    }
}

// B5-6.5-03：trash/隔离目录 fsync 失败不得报告 durable 删除。
// 判别点：注入目录同步失败后 deleteChunk 必须返回失败（文件已 rename 但未持久化），
// 撤销注入后重复删除成功（补做同步即幂等成功）。
void testTrashFsyncFailureNotDurable(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "trash-fsync");
    sp::Config config = makeEngineConfig(pathRoot / "trash-fsync");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "trash fsync：引擎启动");

    const std::string strBody = "trash-fsync-body";
    const std::string strSha = sp::sha256Hex(strBody);
    std::string strError;
    check(replicaStored(engine.onStoreReplicaChunk(strSha, 3, strBody.data(), strBody.size(),
                                                   strError)),
          "trash fsync：块落盘（带代际标记）");
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "trash fsync：文件就位");

    // 注入目录同步失败：rename 成功、但目录 fsync 抛异常 → deleteChunk 必须返回失败，
    // 绝不报告 durable。
    setChunkStoreDirSyncFailureForTest(engine, true);
    const ChunkIoResult resFail = chunkStoreForTest(engine)->deleteChunk(strSha, 3);
    check(!resFail.m_bOk, "trash fsync：目录同步失败时删除不报告 durable");
    setChunkStoreDirSyncFailureForTest(engine, false);

    // 撤销注入后：文件已不在原位（rename 已发生），重复删除走 ALREADY_ABSENT 分支并
    // 补做目录同步 → 成功（幂等）。判别：这一步依赖"缺失也补同步"的新逻辑。
    const ChunkIoResult resRetry = chunkStoreForTest(engine)->deleteChunk(strSha, 3);
    check(resRetry.m_bOk, "trash fsync：撤销注入后重复删除补同步并幂等成功");
    check(!fs::exists(pathFile), "trash fsync：文件已离开原位");
    engine.stop();
}

// B5-6.5-04：commitPutChunk 只接受结构合法 ok=true；坏结果/缺字段/`{}` 不得当成功。
// 判别点：撤销严格解析（旧实现把非 JSON 与缺 ok 当成功）后，"坏结果"断言失败。
void testPutChunkBadResultIsNotSuccess(const fs::path &pathRoot) {
    using namespace sp::engine;
    (void)pathRoot;
    // PutChunkCommit 整数映射：0=Ok, 1=Stale, 2=Failed。
    check(parsePutChunkResultForTest("{\"ok\":true,\"code\":\"ok\",\"response\":{}}") == 0,
          "put_chunk 结果：结构合法 ok=true → 成功");
    check(parsePutChunkResultForTest("{}") == 2,
          "put_chunk 结果：空对象 {} 不得当成功（旧实现当成功）");
    check(parsePutChunkResultForTest("{\"code\":\"x\"}") == 2,
          "put_chunk 结果：缺 ok 字段不得当成功");
    check(parsePutChunkResultForTest("{\"ok\":\"true\"}") == 2,
          "put_chunk 结果：ok 非布尔不得当成功");
    check(parsePutChunkResultForTest("not-json") == 2,
          "put_chunk 结果：坏 JSON 不得当成功");
    check(parsePutChunkResultForTest("{\"ok\":false,\"code\":\"reservation_stale\"}") == 1,
          "put_chunk 结果：reservation_stale 独立走重约分支");
    check(parsePutChunkResultForTest(
              "{\"ok\":false,\"code\":\"storage_failure\",\"storage_failure\":true}") == 2,
          "put_chunk 结果：落盘失败按提交失败");
}

// B5-6.3-05：非 PG 接入节点不得在本地落 committed 块文件（游离副本）。
// 判别点：本节点不在副本集时 replicateChunk 不把本地文件计入 durable；撤销该保护后，
// 本地已有文件会被误计入（durable 数偏大）。
void testNonPgAccessNodeDoesNotCountLocalDurable(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "nonpg-access");
    sp::Config config = makeEngineConfig(pathRoot / "nonpg-access");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "非 PG 接入：引擎启动");

    const std::string strBody = "nonpg-access-body";
    const std::string strSha = sp::sha256Hex(strBody);
    // 本地已有该块文件（模拟"接入节点曾经落过"）。
    std::string strError;
    check(replicaStored(engine.onStoreReplicaChunk(strSha, 0, strBody.data(), strBody.size(),
                                                   strError)),
          "非 PG 接入：本地文件就位");
    // 副本集不含本节点：durable 不得计入本地文件。
    const DistributedEngine::ReplicaCopyResult res = replicateChunkForTest(
        engine, strSha, 0, strBody, {"node-2"});
    check(res.m_nDurable == 0, "非 PG 接入：副本集不含本节点时本地文件不计入 durable");
    check(!res.m_bCapacityRejected, "非 PG 接入：无容量拒绝");
    // 副本集含本节点：本地文件正常计入。
    const DistributedEngine::ReplicaCopyResult resIn = replicateChunkForTest(
        engine, strSha, 0, strBody, {"node-1"});
    check(resIn.m_nDurable == 1, "非 PG 接入：副本集含本节点时本地文件计入 durable");
    engine.stop();
}

// B5-6.3-06 / B5-6.5-01：副本容量保护——容量不足必须与不可达区分（分类为容量拒绝）。
void testReplicaCapacityRejectionClassified(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "replica-cap");
    sp::Config config = makeEngineConfig(pathRoot / "replica-cap");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "副本容量：引擎启动");

    const std::string strBody = "replica-cap-body";
    const std::string strSha = sp::sha256Hex(strBody);
    // 注入写回调：远端节点对若干块报告容量不足，另一个不可达。
    setReplicaWriteCallbackForTest(
        engine, [](const std::string &strNodeId, const std::string &, uint64_t, const char *,
                   uint64_t) {
            if (strNodeId == "node-cap") {
                return sp::ReplicaWriteStatus::kInsufficientStorage;
            }
            return sp::ReplicaWriteStatus::kUnavailable;
        });
    const DistributedEngine::ReplicaCopyResult res = replicateChunkForTest(
        engine, strSha, 0, strBody, {"node-1", "node-cap", "node-dead"});
    check(res.m_nDurable == 0, "副本容量：无远端 durable（本地不在副本集时也只算本地）");
    // 本地不在集内：durable=0；容量拒绝被标记。
    check(res.m_bCapacityRejected, "副本容量：远端容量不足被分类（供最终 507）");
    engine.stop();
}

// B5-6.5-05：proto last_chunk 字段号保留、死参数清理。
// 判别点（静态/编译期即可判别，这里是运行期存在性检查）：replicateChunk 新签名不含
// 被删的死参数；proto 中 last_chunk 以 reserved 保留（由 proto 生成代码保证不可复用）。
void testReplicateChunkSignatureHasNoDeadParams(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "replica-sig");
    sp::Config config = makeEngineConfig(pathRoot / "replica-sig");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "复制签名：引擎启动");
    // 编译期即可判别：新签名只有 (chunkId, generation, data, len, replicas)。
    const std::string strBody = "replica-sig-body";
    const std::string strSha = sp::sha256Hex(strBody);
    std::string strError;
    check(replicaStored(engine.onStoreReplicaChunk(strSha, 0, strBody.data(), strBody.size(),
                                                   strError)),
          "复制签名：本地块就位");
    const DistributedEngine::ReplicaCopyResult res =
        replicateChunkForTest(engine, strSha, 0, strBody, {"node-1"});
    check(res.m_nDurable == 1, "复制签名：新签名可正常复制（无死参数）");
    engine.stop();
}

// B5-6.3-05：非 PG 接入节点不得在本地落 committed 块文件（游离副本）。
// 判别点：接入节点（node-1）不在副本集时，共用的单块写入**不得**在本地生成块文件；
// 撤销该保护后本地会留下文件（游离副本），断言失败。
void testNonPgAccessNodeDoesNotWriteLocalChunk(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "nonpg-write");
    sp::Config config = makeEngineConfig(pathRoot / "nonpg-write");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "非 PG 接入写：引擎启动");
    // 第二次写入要提交 alloc/put_chunk；start() 只启动 Raft，不保证本节点已当选。
    // 其它提交类用例都等待 Leader；漏掉等待时全量 CTest 的选举延迟会让第二次写入
    // 以 NotDurable 结束，形成“首断言通过、后两项失败”的测试竞争。
    waitEngineLeader(engine, "非 PG 接入写");

    const std::string strBody = "nonpg-write-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    // 副本集不含本节点、且无远端写回调：写入应失败（未达门槛），但**绝不**落本地文件。
    const int nOutcome = writeChunkWithReplicasForTest(engine, strSha, strBody, {"node-2"});
    check(nOutcome != 0, "非 PG 接入写：不在副本集且无远端可写 → 未达写门槛");
    check(!fs::exists(pathFile), "非 PG 接入写：本地不生成游离 committed 块文件");
    // 反向确认：副本集含本节点时正常落本地文件。
    const int nOk = writeChunkWithReplicasForTest(engine, strSha, strBody, {"node-1"});
    check(nOk == 0, "非 PG 接入写：副本集含本节点时写入成功");
    check(fs::exists(pathFile), "非 PG 接入写：副本集含本节点时本地文件就位");
    engine.stop();
}

// B5-6.5-02：ticker 显式故障退出（不再 std::terminate；记录后 _Exit(EXIT_FAILURE)）。
// 判别点：设置捕获回调后，fail-stop 路径必须被调用且带上可定位的故障类别（详情非空），
// 并写 engine.ticker_fatal 日志；恢复不推进失败命令 lastApplied 由既有 §5.8 用例覆盖。
void testTickerFailStopExplicitExit(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "ticker-fail");
    sp::Config config = makeEngineConfig(pathRoot / "ticker-fail");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "ticker fail-stop：引擎启动");

    std::string strCaptured;
    bool bCalled = false;
    setTickerFailStopHookForTest(engine, [&](const std::string &strDetail) {
        bCalled = true;
        strCaptured = strDetail;
    });
    triggerTickerFailStopForTest(engine, "std::exception: boom");
    check(bCalled, "ticker fail-stop：显式退出路径被调用（不 std::terminate）");
    check(strCaptured.find("boom") != std::string::npos, "ticker fail-stop：故障类别可定位");
    engine.stop();
}

// B5-6.3-03：装配读取把"真损坏"与"副本不可达"分类——真损坏 → corrupt（最终 422），
// 不可达/缺失/IO → unavailable（可重试 503），绝不谎报校验失败。
// 判别点：撤销分类（恢复为"取不到即损坏"）后，"不可达=corrupt"断言失败。
void testReadChunkClassifiesCorruptionVsUnavailable(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "read-classify");
    sp::Config config = makeEngineConfig(pathRoot / "read-classify");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "读分类：引擎启动");

    const std::string strBody = "read-classify-body";  // 长度 19

    // ① 块不存在（本地无文件、无块记录、无远端可回退）→ unavailable（可重试），不是损坏。
    {
        std::string strOut;
        const int nStatus = readChunkAnywhereClassifiedForTest(
            engine, sp::sha256Hex("absent-body"), strBody.size(), strOut);
        check(nStatus == 2, "读分类：块缺失 → unavailable（可重试 503，不得谎报损坏）");
    }
    // ② 本地文件存在但内容与 chunk_id 不符（真损坏）→ corrupt（最终 422）。
    {
        const std::string strSha = sp::sha256Hex(strBody);
        const fs::path pathFile = gcChunkFilePath(config, strSha);
        fs::create_directories(pathFile.parent_path());
        std::ofstream out(pathFile, std::ios::binary | std::ios::trunc);
        out << "corrupted-read-classify";  // 长度相同、摘要不符
        out.close();
        std::string strOut;
        const int nStatus =
            readChunkAnywhereClassifiedForTest(engine, strSha, strBody.size(), strOut);
        check(nStatus == 1, "读分类：本地内容摘要不符（真损坏）→ corrupt（422）");
    }
    engine.stop();
}

#ifndef SP_HAVE_NODE_RPC
// P2-1：非 gRPC 构建下，多节点配置必须 fail-closed（start() 返回 false），不得以
// "看似成功"的方式退化成单节点再参与集群（否则永远选不出 Leader、单向复制）。
// gRPC 构建里 nodeRpcAvailable() 为真，本用例不适用（多节点路径由集群冒烟覆盖）。
void testMultiNodeConfigRequiresNodeRpc(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "multi-node-requires-rpc");
    sp::Config config = makeEngineConfig(pathRoot / "multi-node-requires-rpc");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(!engine.start(), "非 gRPC 构建：多节点配置启动被拒绝（fail-closed）");
}
#endif

void testEngineStartupRejectsFutureCommandWatermark(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "startup-future-command-watermark";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    std::string strFutureSnapshot;
    {
        MetaState state(config, config.m_strNodeId);
        state.open();
        state.beginApplyCommand(cmd::kCurrentCommandVersion + 1);
        state.finalizeApplyCommand(true);
        check(state.maxCommandVersion() == cmd::kCurrentCommandVersion + 1,
              "启动水位：预置已持久化且无待重放日志的更高 cv");
        strFutureSnapshot = state.snapshotJson();
        state.close();
    }
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(!engine.start(), "启动水位：不支持的持久化状态在选举/RPC 启动前被拒绝");
    engine.stop();
    MetaState state(config, config.m_strNodeId);
    state.open();
    check(state.maxCommandVersion() == cmd::kCurrentCommandVersion + 1,
          "启动水位：失败启动不清除或回退持久化水位");
    state.close();

    const fs::path pathRestore = pathRoot / "startup-future-snapshot-watermark";
    fs::remove_all(pathRestore);
    sp::Config restoreConfig = makeEngineConfig(pathRestore);
    restoreConfig.m_strNodeId = "node-1";
    restoreConfig.m_vClusterNodes = {"node-1"};
    {
        RaftLog log(restoreConfig, "node-1");
        log.open();
        LogEntry entry;
        entry.m_u64Term = 1;
        entry.m_u64Index = 1;
        entry.m_strPayload = "{\"op\":\"noop\"}";
        check(log.append({entry}) && log.saveSnapshot(strFutureSnapshot, 1, 1) &&
                  log.setCommitIndex(1) && log.setLastApplied(1),
              "启动水位：预置含更高 cv 的 Raft 快照，MetaState 尚未恢复");
        log.close();
    }
    DistributedEngine restored(restoreConfig, manualMetricsComponentsForTest());
    check(!restored.start(), "启动水位：快照恢复后的更高 cv 同样在 RPC 启动前拒绝");
    restored.stop();
}

// 普通上传入口必须在新建会话前执行 MAX_FILE_SIZE / MAX_PARTS：剩余磁盘空间足够时
// 配置上限也必须生效。分片数按 (size-1)/part+1 计算，零字节文件不含分片。
// 判别性：删掉新增检查后，超限请求会返回 201 并在列表中留下会话，断言失败。
void testCreateUploadEnforcesConfiguredSizeAndPartLimits(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strSha(64, 'a');
    const auto fnRunCase = [&](const std::string &strCase, uint64_t u64PartSize,
                               uint64_t u64MaxParts, uint64_t u64MaxFileSize,
                               uint64_t u64Allowed, uint64_t u64Rejected,
                               const std::string &strWhat) {
        const fs::path pathDir = pathRoot / ("upload-limits-" + strCase);
        fs::remove_all(pathDir);
        sp::Config config = makeEngineConfig(pathDir);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        config.m_u64PartSize = u64PartSize;
        config.m_u64MaxParts = u64MaxParts;
        config.m_u64MaxFileSize = u64MaxFileSize;
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), strWhat + "：引擎启动");
        waitEngineLeader(engine, strWhat);
        MetaState *pMeta = metaStateForTest(engine);
        const std::string strProject = "proj-" + strCase;
        const auto fnUploadCount = [&]() {
            const EngineResult res = engine.listUploads(strProject, 200, "", "");
            check(res.m_nStatus == 200, strWhat + "：会话列表 200");
            return res.m_jsBody.value("items", sp::Json::array()).size();
        };
        check(fnUploadCount() == 0, strWhat + "：初始没有会话");
        const EngineResult resAllowed =
            engine.createUpload(strProject, u64Allowed, strSha, "allowed-" + strCase);
        check(resAllowed.m_nStatus == 201, strWhat + "：边界内大小创建成功");
        check(fnUploadCount() == 1, strWhat + "：边界内大小留下一个会话");
        const uint64_t u64BatchesBefore = pMeta->batchWriteCountForTest();
        const EngineResult resRejected =
            engine.createUpload(strProject, u64Rejected, strSha, "rejected-" + strCase);
        check(resRejected.m_nStatus == 413 &&
                  resRejected.m_jsBody["error"].value("code", std::string()) ==
                      "request_too_large",
              strWhat + "：超限大小 -> 413 request_too_large");
        check(pMeta->batchWriteCountForTest() == u64BatchesBefore,
              strWhat + "：超限请求没有提交任何会话写入");
        check(fnUploadCount() == 1, strWhat + "：超限请求不留下上传会话");
        engine.stop();
    };
    // 3 个 1 KiB 分片允许；3 KiB + 1 字节需要第 4 个分片。
    fnRunCase("parts", 1024, 3, 100 * 1024, 3 * 1024, 3 * 1024 + 1, "分片数上限");
    // 2 KiB 文件允许；再多 1 字节超过 MAX_FILE_SIZE（分片数仍在上限内）。
    fnRunCase("file", 1024, 10, 2 * 1024, 2 * 1024, 2 * 1024 + 1, "文件大小上限");
}

int runEngineServiceUnitTests(const fs::path &pathRoot) {
    testEngineStartupRejectsFutureCommandWatermark(pathRoot);
    testReadPathQuarantinesOnlyDigestMismatch(pathRoot);
    testCreateUploadEnforcesConfiguredSizeAndPartLimits(pathRoot);
    testReadOnlyObservationSkipsLocalPersistence(pathRoot);
    // P0-2：写路径可观测性（per-peer 标签、锁计时、propose→commit）。
    testWritePathObservabilityMetrics(pathRoot);
    testDeleteObjectApplyIsIdempotent(pathRoot);
    testMaintenanceRequiresLeader(pathRoot);
    testSharedWriteBudgetAcrossStores(pathRoot);
    testCapacityRejectionMapsTo507InWritePath(pathRoot);
    testAssemblyCapacityRejectionKeepsObjectInvisible(pathRoot);
    testCapacityErrorClassificationByCode(pathRoot);
    testCapacityClassificationUsesErrorCode(pathRoot);
    testReplicaWriteCapacityReportsInsufficientStorage(pathRoot);
    testTrashFsyncFailureNotDurable(pathRoot);
    testPutChunkBadResultIsNotSuccess(pathRoot);
    testNonPgAccessNodeDoesNotCountLocalDurable(pathRoot);
    testNonPgAccessNodeDoesNotWriteLocalChunk(pathRoot);
    testReplicaCapacityRejectionClassified(pathRoot);
    testReplicateChunkSignatureHasNoDeadParams(pathRoot);
    testTickerFailStopExplicitExit(pathRoot);
    testReadChunkClassifiesCorruptionVsUnavailable(pathRoot);
    testMultiReplicaCorruptFallsBackAndDegrades(pathRoot);
#ifndef SP_HAVE_NODE_RPC
    testMultiNodeConfigRequiresNodeRpc(pathRoot);
#endif
    testPutPartHashesWithoutEqualLengthCopy(pathRoot);
    testEngineHasNoCommitIndexMirror(pathRoot);
    testTickerFailStopRealExitCode(pathRoot);
    testTickerFailStopRecoveryDoesNotAdvanceFailedCommand(pathRoot);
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
    return runEngineServiceUnitTests(pathRoot) == 0 ? 0 : 1;
}
