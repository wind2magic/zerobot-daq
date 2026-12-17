// 转换任务取消/失败终态裁决（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include "engine/lineage_auth.h"
#include "engine/lineage_store.h"


// 3.4 心跳/取消整份覆盖任务 JSON。对同一任务交错 apply 心跳与取消，取消标记不得丢失。
// 判别性：恢复整份覆盖（旧实现）后，"心跳不清除取消标记"与"取消不回退租约"两处失败。
void testConversionTransitionFieldMerge(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "conv-merge");
    DistributedEngine engine(makeEngineConfig(pathRoot / "conv-merge"));
    check(engine.start(), "转换流转合并：引擎启动");
    const std::string strProject = "proj-merge";
    const std::string strTaskId = "task-merge";
    const std::string strWorker = "worker-merge";
    const int64_t i64LeaseOld = 1780022000000;

    auto seedTask = [&](bool bCancelRequested, int64_t i64Lease) {
        sp::Json jsTask = {{"task_id", strTaskId},
                           {"project_id", strProject},
                           {"state", "RUNNING"},
                           {"worker_id", strWorker},
                           {"lease_expires_ms", i64Lease},
                           {"server_now_ms", i64Lease - 90000},
                           {"attempts", 1},
                           {"progress", 10},
                           {"cancel_requested", bCancelRequested}};
        (void)applyCommandForTest(engine,
                                  cmd::encodePutConversion(strTaskId, sp::dumpJson(jsTask)));
    };
    auto transition = [&](const sp::Json &jsNext) {
        return sp::parseJsonStrict(
            applyCommandForTest(
                engine, cmd::encodeTransitionConversion(strProject, strTaskId, sp::dumpJson(jsNext),
                                                        false)),
            "transition");
    };

    // ① 取消已提交（cancel_requested=true），随后一条基于更早快照的心跳（cancel_requested
    //    缺失/false）不得把它清回 false。
    seedTask(false, i64LeaseOld);
    const sp::Json jsCancel = transition({{"task_id", strTaskId},
                                          {"project_id", strProject},
                                          {"state", "RUNNING"},
                                          {"worker_id", strWorker},
                                          {"lease_expires_ms", i64LeaseOld},
                                          {"cancel_requested", true}});
    check(jsCancel.value("ok", false), "转换流转合并：取消标记已提交");
    check(jsCancel.value("response", sp::Json::object()).value("cancel_requested", false),
          "转换流转合并：apply 响应回带 cancel_requested=true");

    const sp::Json jsHeartbeat = transition({{"task_id", strTaskId},
                                             {"project_id", strProject},
                                             {"state", "RUNNING"},
                                             {"worker_id", strWorker},
                                             {"lease_expires_ms", i64LeaseOld + 30000},
                                             {"progress", 42}});
    check(jsHeartbeat.value("ok", false), "转换流转合并：心跳成功");
    check(jsHeartbeat.value("response", sp::Json::object()).value("cancel_requested", false),
          "转换流转合并：心跳不得清除 cancel_requested（旧实现写回 false）");
    check(jsHeartbeat.value("response", sp::Json::object()).value("progress", 0) == 42,
          "转换流转合并：心跳更新 progress");

    const auto optStored = conversionRawForTest(engine, strTaskId);
    check(optStored.has_value(), "转换流转合并：任务记录可读");
    if (optStored.has_value()) {
        const sp::Json jsStored = sp::parseJsonStrict(*optStored, "task");
        check(jsStored.value("cancel_requested", false),
              "转换流转合并：状态机内 cancel_requested 仍为 true");
    }

    // ② 取消基于陈旧快照（旧租约）不得把刚续过的 lease_expires_ms 写回旧值。
    seedTask(false, i64LeaseOld);
    const sp::Json jsRenew = transition({{"task_id", strTaskId},
                                         {"project_id", strProject},
                                         {"state", "RUNNING"},
                                         {"worker_id", strWorker},
                                         {"lease_expires_ms", i64LeaseOld + 60000},
                                         {"progress", 20}});
    check(jsRenew.value("ok", false), "转换流转合并：续租成功");
    const sp::Json jsCancelStale = transition({{"task_id", strTaskId},
                                               {"project_id", strProject},
                                               {"state", "RUNNING"},
                                               {"worker_id", strWorker},
                                               {"lease_expires_ms", i64LeaseOld},
                                               {"cancel_requested", true}});
    check(jsCancelStale.value("ok", false), "转换流转合并：陈旧快照取消成功");
    check(jsCancelStale.value("response", sp::Json::object())
                  .value("lease_expires_ms", int64_t{0}) == i64LeaseOld + 60000,
          "转换流转合并：取消不得把租约写回旧值（旧实现提前回收仍在运行的任务）");
    check(jsCancelStale.value("response", sp::Json::object()).value("cancel_requested", false),
          "转换流转合并：取消置位 cancel_requested");
    engine.stop();
}

// §3.1 第 3/4 条：conversion_cancel_resolution 功能标记——cv=3 启用命令 apply、meta CF 的
// feature/ 键、**键缺失 = 未启用**、随 v2 与 format:3 快照保存与恢复，不新增 CF。
// 判别性：把标记挪到别的 CF（或从快照导出里去掉）则"快照往返后仍启用"失败；把解码改成
// "键缺失视为已启用"则"全新库 / 旧 v2 快照 = 未启用"失败。
void testConversionCancelResolutionFlagProtocol(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cancel-flag");
    sp::Config config = makeEngineConfig(pathRoot / "cancel-flag");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "取消裁决标记：引擎启动");
    waitEngineLeader(engine, "取消裁决标记");
    check(!cancelResolutionFlag(engine), "取消裁决标记：键缺失 = 未启用");

    const sp::Json jsEnable = applied(applyCommandForTest(engine, kEnableCancelResolution));
    check(jsEnable.value("ok", false) &&
              jsEnable.value("response", sp::Json::object()).value("enabled", false),
          "取消裁决标记：enable_conversion_cancel_resolution(cv=3) apply 成功");
    check(cancelResolutionFlag(engine), "取消裁决标记：meta CF 的 feature/conversion_cancel_resolution 置 enabled=true");
    // 公开面：accessor 与磁盘形态同向；编码器与登记表一致（op 名 + cv=3）。
    check(engine.conversionCancelResolutionEnabled(),
          "取消裁决标记：conversionCancelResolutionEnabled() 读到已启用");
    const sp::Json jsWire = sp::parseJsonStrict(
        cmd::encodeEnableConversionCancelResolution(true), "enable_conversion_cancel_resolution");
    check(jsWire.value("op", std::string()) == cmd::kEnableConversionCancelResolution &&
              jsWire.value("cv", 0ULL) == 3ULL && jsWire.value("enabled", false),
          "取消裁决标记：启用命令的 wire 形态是 op + cv=3 + enabled");
    check(cmd::minimumCommandVersionForOp(cmd::kEnableConversionCancelResolution) == 3ULL,
          "取消裁决标记：登记表把启用命令固定为 cv=3");
    (void)applyCommandForTest(engine, kDisableCancelResolution);
    check(!cancelResolutionFlag(engine), "取消裁决标记：可再次关闭（幂等覆盖同一键）");
    (void)applyCommandForTest(engine, kEnableCancelResolution);

    MetaState *pMeta = metaStateForTest(engine);
    const std::string strSnapshot = pMeta->snapshotJson();
    SnapshotFileDescriptor desc;
    check(pMeta->exportSnapshotFile(1, 1, &desc), "取消裁决标记：导出 format:3 快照");
    engine.stop();

    // v2 快照往返。
    fs::remove_all(pathRoot / "cancel-flag-v2");
    MetaState stateV2(makeEngineConfig(pathRoot / "cancel-flag-v2"), "node-2");
    stateV2.open();
    check(!cancelResolutionFlag(stateV2), "取消裁决标记：全新库未启用");
    check(stateV2.restoreSnapshotJson(strSnapshot), "取消裁决标记：恢复 v2 快照成功");
    check(cancelResolutionFlag(stateV2), "取消裁决标记：标记随 v2 快照保存与恢复");
    stateV2.close();

    // 旧 v2 快照缺键 = 未启用（保守方向）。
    fs::remove_all(pathRoot / "cancel-flag-old");
    MetaState stateOld(makeEngineConfig(pathRoot / "cancel-flag-old"), "node-3");
    stateOld.open();
    const std::string strOldSnapshot = stateOld.snapshotJson();
    stateOld.close();
    fs::remove_all(pathRoot / "cancel-flag-oldrestore");
    MetaState stateOldRestore(makeEngineConfig(pathRoot / "cancel-flag-oldrestore"), "node-4");
    stateOldRestore.open();
    check(stateOldRestore.restoreSnapshotJson(strOldSnapshot), "取消裁决标记：恢复旧 v2 快照成功");
    check(!cancelResolutionFlag(stateOldRestore), "取消裁决标记：旧 v2 快照缺键 = 未启用（保守方向）");
    stateOldRestore.close();

    // format:3 快照往返。
    fs::remove_all(pathRoot / "cancel-flag-v3");
    MetaState stateV3(makeEngineConfig(pathRoot / "cancel-flag-v3"), "node-5");
    stateV3.open();
    check(stateV3.restoreSnapshotFile(desc, 1, 1), "取消裁决标记：安装 format:3 快照成功");
    check(cancelResolutionFlag(stateV3), "取消裁决标记：标记随 format:3 快照保存与恢复");
    stateV3.close();
}

// §9 核心判据：启用后由**当前记录的 cancel_requested** 裁决失败终态。
// 判别性：去掉 apply 内的取消裁决（只信命令里的 state）则"实际写 CANCELED / 清空 error"
// 失败；把改写放到 worker 归属校验**之前**（或借此跳过校验）则"错误 worker 被拒"失败。
void testConversionCancelResolutionAdjudicatesFailure(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cancel-resolve");
    sp::Config config = makeEngineConfig(pathRoot / "cancel-resolve");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "取消裁决：引擎启动");
    waitEngineLeader(engine, "取消裁决");

    const std::string strProject = "proj-cancel";
    const std::string strTask = "task-cancel";
    const std::string strWorker = "worker-ok";
    const int64_t i64Lease = 1780100000000;
    const std::string strCompleted = "2026-06-01T00:00:00Z";

    // ① 未启用标记：取消已提交 + fail 命令 → 仍写 FAILED（启用边界之前的日志逐字重放）。
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTask, conversionRecordJson(strProject, strTask, "RUNNING", strWorker, true,
                                                  i64Lease, 30)));
    const sp::Json jsLegacyApply =
        applied(applyCommandForTest(engine, transitionCommand(strProject, strTask, "FAILED",
                                                              strWorker, "converter crashed",
                                                              strCompleted)));
    check(jsLegacyApply.value("ok", false), "取消裁决：未启用标记时 fail 流转成功（历史语义）");
    const sp::Json jsLegacy = jsLegacyApply.value("response", sp::Json::object());
    check(jsLegacy.value("state", std::string()) == "FAILED",
          "取消裁决：未启用标记时 RUNNING+cancel_requested 仍写 FAILED（历史语义不变）");
    check(jsLegacy.value("error", std::string()) == "converter crashed",
          "取消裁决：未启用标记时保留失败原因");

    // ② 启用标记：**同一条**（基于更早快照的）fail 命令 → 实际 CANCELED、error 清空、
    //    完成时间保留、cancel_requested 仍为真，且响应回带实际最终记录。
    check(applied(applyCommandForTest(engine, kEnableCancelResolution)).value("ok", false),
          "取消裁决：启用标记成功");
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTask, conversionRecordJson(strProject, strTask, "RUNNING", strWorker, true,
                                                  i64Lease, 30)));
    const sp::Json jsResolvedApply =
        applied(applyCommandForTest(engine, transitionCommand(strProject, strTask, "FAILED",
                                                              strWorker, "converter crashed",
                                                              strCompleted)));
    check(jsResolvedApply.value("ok", false), "取消裁决：启用后 fail 流转成功");
    const sp::Json jsResolved = jsResolvedApply.value("response", sp::Json::object());
    check(jsResolved.value("state", std::string()) == "CANCELED",
          "取消裁决：RUNNING+cancel_requested 的 fail 实际写 CANCELED");
    check(jsResolved.contains("error") && jsResolved["error"].is_null(),
          "取消裁决：CANCELED 清空失败 error");
    check(jsResolved.value("completed_at", std::string()) == strCompleted,
          "取消裁决：保留完成时间");
    check(jsResolved.value("cancel_requested", false), "取消裁决：cancel_requested 保持为真");
    const auto optStored = conversionRawForTest(engine, strTask);
    check(optStored.has_value() &&
              sp::parseJsonStrict(*optStored, "task").value("state", std::string()) == "CANCELED",
          "取消裁决：状态机内记录确实为 CANCELED（响应 = 实际最终记录）");

    // ③ 错误 worker：归属校验先于取消改写执行——不得因为"反正会写 CANCELED"就放行他人上报。
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTask, conversionRecordJson(strProject, strTask, "RUNNING", strWorker, true,
                                                  i64Lease, 30)));
    const sp::Json jsWrong =
        applied(applyCommandForTest(engine, transitionCommand(strProject, strTask, "FAILED",
                                                              "worker-evil", "crashed",
                                                              strCompleted)));
    check(!jsWrong.value("ok", false) && jsWrong.value("code", std::string()) == "invalid_state",
          "取消裁决：错误 worker 的 fail 被拒（鉴权先于取消改写）");
    const sp::Json jsUntouched =
        sp::parseJsonStrict(conversionRawForTest(engine, strTask).value_or("{}"), "task");
    check(jsUntouched.value("state", std::string()) == "RUNNING" &&
              jsUntouched.value("cancel_requested", false) &&
              !jsUntouched.contains("error"),
          "取消裁决：被拒的请求一字不改（仍 RUNNING / 无 error）");

    // ④ 完成与取消分开处理：已发布成功结果**不**因 cancel_requested 被改成取消；
    //    SUCCEEDED 之后的迟到 fail / cancel 不得覆盖结果。
    const std::string strResultPkg = "pkg-cancel-result";
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(strResultPkg, pkgMetaJson(strProject, strResultPkg, 1)));
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(
                                  strResultPkg, 1,
                                  blobGcVersionJson(strResultPkg, std::string(), "PUBLISHED", false)));
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTask, conversionRecordJson(strProject, strTask, "RUNNING", strWorker, true,
                                                  i64Lease, 30)));
    sp::Json jsDone = sp::parseJsonStrict(conversionRawForTest(engine, strTask).value_or("{}"),
                                         "task");
    jsDone["state"] = "SUCCEEDED";
    jsDone["result_package_id"] = strResultPkg;
    jsDone["result_version"] = 1;
    jsDone["completed_at"] = strCompleted;
    const sp::Json jsSucceeded = responseOf(applyCommandForTest(
        engine, cmd::encodeTransitionConversion(strProject, strTask, sp::dumpJson(jsDone))));
    check(jsSucceeded.value("state", std::string()) == "SUCCEEDED",
          "取消裁决：已请求取消不把已发布成功改成取消（完成与取消分开处理）");
    const sp::Json jsLateFail =
        applied(applyCommandForTest(engine, transitionCommand(strProject, strTask, "FAILED",
                                                              strWorker, "late", strCompleted)));
    check(!jsLateFail.value("ok", false) &&
              jsLateFail.value("code", std::string()) == "invalid_state",
          "取消裁决：SUCCEEDED 后的迟到 fail 被拒");
    const sp::Json jsLateCancel =
        applied(applyCommandForTest(engine, transitionCommand(strProject, strTask, "CANCELED",
                                                              strWorker, nullptr, strCompleted)));
    check(!jsLateCancel.value("ok", false), "取消裁决：SUCCEEDED 后的迟到 cancel 被拒");
    const sp::Json jsStoredDone =
        sp::parseJsonStrict(conversionRawForTest(engine, strTask).value_or("{}"), "task");
    check(jsStoredDone.value("state", std::string()) == "SUCCEEDED" &&
              jsStoredDone.value("result_package_id", std::string()) == strResultPkg,
          "取消裁决：终态与结果包一字不改");
    engine.stop();
}

// §9：心跳只合并允许字段（不撤销取消、不改写既有终态）；租约回收在 CAS / 时间检查通过后
// 不得把已请求取消的任务重新排队，而是推进 CANCELED（取消后不再被领取）。
// 判别性：去掉回收分支的取消裁决则任务被重新排回 QUEUED、可再次领取，"不再领取"失败。
void testConversionCancelLeaseRecoveryDoesNotRequeue(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cancel-recovery");
    sp::Config config = makeEngineConfig(pathRoot / "cancel-recovery");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "取消回收：引擎启动");
    waitEngineLeader(engine, "取消回收");

    const std::string strProject = "proj-cancel-recovery";
    const std::string strTask = "task-cancel-recovery";
    const std::string strWorker = "worker-lease";
    const int64_t i64Lease = 1780110000000;
    // 回收命令（由 Leader 扫描时的快照构造）：当时记录里**还没有** cancel_requested。
    const std::string strReclaim =
        transitionCommand(strProject, strTask, "QUEUED", std::string(), nullptr, std::string(),
                          true, i64Lease, strWorker, i64Lease);

    // ① 未启用标记：租约到期 + 未用尽 → 重新排队（历史语义）。
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTask, conversionRecordJson(strProject, strTask, "RUNNING", strWorker, false,
                                                  i64Lease, 40)));
    const sp::Json jsRequeued = responseOf(applyCommandForTest(engine, strReclaim));
    check(jsRequeued.value("state", std::string()) == "QUEUED",
          "取消回收：未启用标记时回收仍重新排队（历史语义）");

    // ② 启用标记后：快照里没有取消、但**当前记录**已请求取消（取消在扫描之后提交）——
    //    回收必须推进 CANCELED，绝不能把任务重新排队。
    check(applied(applyCommandForTest(engine, kEnableCancelResolution)).value("ok", false),
          "取消回收：启用标记成功");
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTask, conversionRecordJson(strProject, strTask, "RUNNING", strWorker, false,
                                                  i64Lease, 40)));
    const sp::Json jsReqCancel = responseOf(applyCommandForTest(
        engine, cmd::encodeTransitionConversion(
                    strProject, strTask,
                    sp::dumpJson(sp::Json{{"task_id", strTask},
                                          {"project_id", strProject},
                                          {"state", "RUNNING"},
                                          {"worker_id", strWorker},
                                          {"lease_expires_ms", i64Lease},
                                          {"cancel_requested", true}}))));
    check(jsReqCancel.value("cancel_requested", false), "取消回收：取消已提交");

    const sp::Json jsResolved = responseOf(applyCommandForTest(engine, strReclaim));
    check(jsResolved.value("state", std::string()) == "CANCELED",
          "取消回收：已请求取消的任务不被重新排队，推进 CANCELED");
    check(jsResolved.value("lease_expires_ms", int64_t{0}) == 0,
          "取消回收：CANCELED 终态清空租约");
    check(jsResolved.contains("error") && jsResolved["error"].is_null(),
          "取消回收：CANCELED 不携带失败原因");
    const std::string strCompletedAt = jsResolved.value("completed_at", std::string());
    check(!strCompletedAt.empty() && sp::parseRfc3339(strCompletedAt).has_value(),
          "取消回收：完成时间由命令携带的 now_ms 确定性推导（apply 不读时钟）");
    // 取消后不再被领取：QUEUED 才会被 claim 命中，CANCELED 必须得 204。
    const auto resClaim = engine.claimConversion(strProject, "worker-next");
    check(resClaim.m_nStatus == 204, "取消回收：取消后的任务不再被重新领取（204）");

    // ③ 回收命令来自更早快照且此刻记录仍是 RUNNING（无取消）：照常重新排队（判据只作用于
    //    取消，不改变正常回收语义）。
    const std::string strTask2 = "task-cancel-recovery-plain";
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTask2, conversionRecordJson(strProject, strTask2, "RUNNING", strWorker,
                                                   false, i64Lease, 40)));
    const sp::Json jsPlain = responseOf(applyCommandForTest(
        engine, transitionCommand(strProject, strTask2, "QUEUED", std::string(), nullptr,
                                  std::string(), true, i64Lease, strWorker, i64Lease)));
    check(jsPlain.value("state", std::string()) == "QUEUED",
          "取消回收：未请求取消的任务照常重新排队（新判据不改变正常回收）");
    engine.stop();
}

// §9：心跳只合并允许字段——不撤销取消、不改写既有终态；LATE 请求不得覆盖终态。
void testConversionCancelHeartbeatKeepsCancelFlag(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cancel-heartbeat");
    sp::Config config = makeEngineConfig(pathRoot / "cancel-heartbeat");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "取消心跳：引擎启动");
    waitEngineLeader(engine, "取消心跳");

    const std::string strProject = "proj-cancel-hb";
    const std::string strTask = "task-cancel-hb";
    const std::string strWorker = "worker-hb";
    const int64_t i64Lease = 1780120000000;
    (void)applyCommandForTest(engine, kEnableCancelResolution);

    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTask, conversionRecordJson(strProject, strTask, "RUNNING", strWorker, true,
                                                  i64Lease, 10)));
    // 基于更早快照的心跳（cancel_requested 缺失、progress 更大、租约更晚、server_now_ms 更晚）：
    // 只合并允许字段，取消标记与状态不得被改写。
    const sp::Json jsHb = responseOf(applyCommandForTest(
        engine, cmd::encodeTransitionConversion(
                    strProject, strTask,
                    sp::dumpJson(sp::Json{{"task_id", strTask},
                                          {"project_id", strProject},
                                          {"state", "RUNNING"},
                                          {"worker_id", strWorker},
                                          {"lease_expires_ms", i64Lease + 30000},
                                          {"server_now_ms", i64Lease},
                                          {"progress", 55}}))));
    check(jsHb.value("cancel_requested", false), "取消心跳：心跳不撤销 cancel_requested");
    check(jsHb.value("state", std::string()) == "RUNNING", "取消心跳：心跳不改写状态");
    check(jsHb.value("progress", 0) == 55, "取消心跳：心跳照常合并 progress");
    check(jsHb.value("lease_expires_ms", int64_t{0}) == i64Lease + 30000,
          "取消心跳：心跳照常续租（取较大值）");
    engine.stop();
}

// §9 + §12.2：两节点从**相同快照**重放**相同日志**得到相同终态（标记随快照而来，不是本机
// 配置），并且都按当前取消标记裁决。判别性：把标记读成"本机配置"或让裁决依赖本机状态，
// 则 B 节点（只恢复过快照、从未在本机启用过标记）的结果与 A 不同。
void testConversionCancelReplayDeterminismFromSnapshot(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-cancel-replay";
    const std::string strWorker = "worker-replay";
    const std::string strTaskFail = "task-replay-fail";
    const std::string strTaskReclaim = "task-replay-reclaim";
    const int64_t i64Lease = 1780130000000;
    const std::string strCompleted = "2026-06-02T00:00:00Z";

    fs::remove_all(pathRoot / "cancel-replay-a");
    sp::Config configA = makeEngineConfig(pathRoot / "cancel-replay-a");
    configA.m_strNodeId = "node-a";
    configA.m_vClusterNodes = {"node-a"};
    DistributedEngine engineA(configA);
    check(engineA.start(), "取消重放：节点 A 启动");
    waitEngineLeader(engineA, "取消重放 A");
    // A 的现场：两个 RUNNING 任务都已请求取消；标记已启用。
    (void)applyCommandForTest(
        engineA, cmd::encodePutConversion(
                     strTaskFail, conversionRecordJson(strProject, strTaskFail, "RUNNING",
                                                       strWorker, true, i64Lease, 30)));
    (void)applyCommandForTest(
        engineA, cmd::encodePutConversion(
                     strTaskReclaim, conversionRecordJson(strProject, strTaskReclaim, "RUNNING",
                                                          strWorker, true, i64Lease, 30)));
    check(applied(applyCommandForTest(engineA, kEnableCancelResolution)).value("ok", false),
          "取消重放：节点 A 启用标记");
    const std::string strSnapshot = metaStateForTest(engineA)->snapshotJson();

    // 节点 B：独立库，只从**同一快照**恢复（本机从未启用过标记）。
    fs::remove_all(pathRoot / "cancel-replay-b");
    sp::Config configB = makeEngineConfig(pathRoot / "cancel-replay-b");
    configB.m_strNodeId = "node-b";
    configB.m_vClusterNodes = {"node-b"};
    DistributedEngine engineB(configB);
    check(engineB.start(), "取消重放：节点 B 启动");
    waitEngineLeader(engineB, "取消重放 B");
    check(!cancelResolutionFlag(engineB), "取消重放：节点 B 本机未启用标记（未恢复快照前）");
    check(metaStateForTest(engineB)->restoreSnapshotJson(strSnapshot),
          "取消重放：节点 B 恢复同一快照");
    check(cancelResolutionFlag(engineB), "取消重放：标记随快照到达节点 B");

    // 相同日志（同一索引、同一字节）分别施加到两个节点。
    const uint64_t u64Index = 90000;
    const std::string strFailCmd = transitionCommand(strProject, strTaskFail, "FAILED", strWorker,
                                                    "converter crashed", strCompleted);
    const std::string strReclaimCmd =
        transitionCommand(strProject, strTaskReclaim, "QUEUED", std::string(), nullptr,
                          std::string(), true, i64Lease, strWorker, i64Lease);
    const sp::Json jsFailA = applied(applyCommandForTest(engineA, strFailCmd, u64Index));
    const sp::Json jsFailB = applied(applyCommandForTest(engineB, strFailCmd, u64Index));
    check(jsFailA.value("ok", false) && jsFailB.value("ok", false),
          "取消重放：两节点都接受同一条 fail 命令");
    check(sp::dumpJson(jsFailA) == sp::dumpJson(jsFailB),
          "取消重放：同一条日志在两个节点得到逐字节相同的 apply 结果");
    const sp::Json jsReclaimA = applied(applyCommandForTest(engineA, strReclaimCmd, u64Index + 1));
    const sp::Json jsReclaimB = applied(applyCommandForTest(engineB, strReclaimCmd, u64Index + 1));
    check(sp::dumpJson(jsReclaimA) == sp::dumpJson(jsReclaimB),
          "取消重放：回收命令在两个节点得到逐字节相同的结果");

    const std::string strRecA = conversionRawForTest(engineA, strTaskFail).value_or("");
    const std::string strRecB = conversionRawForTest(engineB, strTaskFail).value_or("");
    check(!strRecA.empty() && strRecA == strRecB, "取消重放：两节点终态记录相同");
    check(sp::parseJsonStrict(strRecA, "task").value("state", std::string()) == "CANCELED",
          "取消重放：两节点都按当前取消标记写 CANCELED");
    const std::string strRecvA = conversionRawForTest(engineA, strTaskReclaim).value_or("");
    const std::string strRecvB = conversionRawForTest(engineB, strTaskReclaim).value_or("");
    check(!strRecvA.empty() && strRecvA == strRecvB &&
              sp::parseJsonStrict(strRecvA, "task").value("state", std::string()) == "CANCELED",
          "取消重放：回收路径的终态同样逐字节一致且为 CANCELED");
    engineA.stop();
    engineB.stop();
}

// §9：failConversion 的响应与指标按**实际** CANCELED / FAILED 分类（不用 Leader 预读快照）。
// 判别性：若让 apply 只按命令里的 state 落盘（不裁决），"响应/指标为 canceled 且记录也是
// CANCELED"必然失败；若指标取 Leader 预读而不是 apply 结果，一旦二者分叉就会不一致。
void testConversionFailResponseAndMetricsFollowActualState(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cancel-fail-metrics");
    sp::Config config = makeEngineConfig(pathRoot / "cancel-fail-metrics");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "取消失败指标：引擎启动");
    waitEngineLeader(engine, "取消失败指标");

    const std::string strProject = "proj-cancel-metrics";
    const std::string strWorker = "worker-metrics";
    const std::string strTaskCanceled = "task-metrics-canceled";
    const std::string strTaskFailed = "task-metrics-failed";
    const int64_t i64Lease = 1780140000000;
    (void)applyCommandForTest(engine, kEnableCancelResolution);

    // ① 取消已提交（RUNNING 上的停止请求）→ failConversion 回带实际 CANCELED，指标记 canceled。
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTaskCanceled,
                    conversionRecordJson(strProject, strTaskCanceled, "RUNNING", strWorker, false,
                                         i64Lease, 30)));
    const auto resCancel = engine.cancelConversion(strProject, strTaskCanceled);
    check(resCancel.m_nStatus == 200 && resCancel.m_jsBody.value("cancel_requested", false),
          "取消失败指标：停止请求已提交（cancel_requested=true）");
    const int64_t i64CanceledBefore = metricCounter("sp_conversions_canceled_total");
    const int64_t i64FailedBefore = metricCounter("sp_conversions_failed_total");
    const auto resFail = engine.failConversion(strProject, strTaskCanceled, strWorker,
                                               "worker crashed");
    check(resFail.m_nStatus == 200, "取消失败指标：failConversion 200");
    check(resFail.m_jsBody.value("state", std::string()) == "CANCELED",
          "取消失败指标：响应按实际终态 CANCELED");
    check(resFail.m_jsBody.contains("error") && resFail.m_jsBody["error"].is_null(),
          "取消失败指标：响应清空失败原因");
    const sp::Json jsStoredCanceled =
        sp::parseJsonStrict(conversionRawForTest(engine, strTaskCanceled).value_or("{}"), "task");
    check(jsStoredCanceled.value("state", std::string()) == "CANCELED",
          "取消失败指标：状态机记录为 CANCELED");
    check(metricCounter("sp_conversions_canceled_total") == i64CanceledBefore + 1,
          "取消失败指标：指标记 sp_conversions_canceled_total");
    check(metricCounter("sp_conversions_failed_total") == i64FailedBefore,
          "取消失败指标：指标不记 sp_conversions_failed_total");

    // ② 未请求取消 → 仍写 FAILED，指标记 failed。
    (void)applyCommandForTest(
        engine, cmd::encodePutConversion(
                    strTaskFailed,
                    conversionRecordJson(strProject, strTaskFailed, "RUNNING", strWorker, false,
                                         i64Lease, 30)));
    const int64_t i64CanceledBefore2 = metricCounter("sp_conversions_canceled_total");
    const int64_t i64FailedBefore2 = metricCounter("sp_conversions_failed_total");
    const auto resFailed = engine.failConversion(strProject, strTaskFailed, strWorker,
                                                 "converter crashed");
    check(resFailed.m_nStatus == 200 &&
              resFailed.m_jsBody.value("state", std::string()) == "FAILED" &&
              resFailed.m_jsBody.value("error", std::string()) == "converter crashed",
          "取消失败指标：未请求取消时仍写 FAILED 并保留原因");
    check(metricCounter("sp_conversions_failed_total") == i64FailedBefore2 + 1 &&
              metricCounter("sp_conversions_canceled_total") == i64CanceledBefore2,
          "取消失败指标：指标记 sp_conversions_failed_total");
    engine.stop();
}

// §5.1 能力感知领取：任务冻结 required_capabilities 时只有声明覆盖的 Worker 能领取；
// 不匹配不消耗 attempts、不写领取记录；旧任务对未声明能力的旧 Worker 保持可领；
// apply 层拒绝旧命令领取带能力要求的任务（capability_mismatch），任务保持 QUEUED。
void testConversionCapabilityClaim(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "conv-capability");
    sp::Config config = makeEngineConfig(pathRoot / "conv-capability");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "能力领取：引擎启动");
    waitEngineLeader(engine, "能力领取");

    const std::string strProject = "proj-capability";
    const sp::Json jsRequired = {{"converter", "lerobot-event-qc"},
                                 {"modes", sp::Json::array({"annotated_multimodal_v1"})},
                                 {"report_schema_versions", sp::Json::array({"2"})},
                                 {"qc_rule_versions", sp::Json::array({"qc_v3.0"})},
                                 {"extractor_versions", sp::Json::array({"fx_v2.0"})}};
    auto capabilities = [](const std::string &strMode) {
        return sp::Json{
            {"converters",
             sp::Json::array({{{"name", "lerobot-event-qc"}, {"version", "0.4.0"}}})},
            {"modes", sp::Json::array({strMode})},
            {"report_schema_versions", sp::Json::array({"2"})},
            {"qc_rule_versions", sp::Json::array({"qc_v3.0"})},
            {"extractor_versions", sp::Json::array({"fx_v2.0"})}};
    };
    auto seedTask = [&](const std::string &strTaskId, const sp::Json &jsExtra) {
        sp::Json jsTask = {{"task_id", strTaskId},
                           {"project_id", strProject},
                           {"state", "QUEUED"},
                           {"worker_id", ""},
                           {"attempts", 0},
                           {"progress", 0},
                           {"converter", "lerobot-event-qc"},
                           {"parameters", sp::Json::object()}};
        for (const auto &[strKey, jsValue] : jsExtra.items()) {
            jsTask[strKey] = jsValue;
        }
        (void)applyCommandForTest(engine,
                                  cmd::encodePutConversion(strTaskId, sp::dumpJson(jsTask)));
    };
    auto taskOf = [&](const std::string &strTaskId) {
        return sp::parseJsonStrict(conversionRawForTest(engine, strTaskId).value_or("{}"), "task");
    };

    // ① 带能力要求的任务：无声明（旧 Worker）与各字段不匹配都领不到，任务保持 QUEUED、
    //    attempts=0、worker_id 为空，也不写领取幂等记录。
    const std::string strTaskCap = "task-cap";
    seedTask(strTaskCap, {{"required_capabilities", jsRequired}});
    auto checkUnclaimed = [&](const std::string &strWhat) {
        const sp::Json jsStored = taskOf(strTaskCap);
        check(jsStored.value("state", std::string()) == "QUEUED" &&
                  jsStored.value("attempts", -1) == 0 &&
                  jsStored.value("worker_id", std::string()).empty(),
              "能力领取：" + strWhat + " 后任务保持 QUEUED、attempts=0");
    };
    const auto resLegacy = engine.claimConversion(strProject, "worker-legacy");
    check(resLegacy.m_nStatus == 204,
          "能力领取：旧 Worker（无 capabilities）领不到带能力要求的任务（204）");
    checkUnclaimed("旧 Worker 领取失败");
    check(engine.claimConversion(strProject, "worker-wrong-mode",
                                 capabilities("annotated_multimodal_v2"))
                  .m_nStatus == 204,
          "能力领取：mode 不匹配领不到（204）");
    checkUnclaimed("mode 不匹配");
    check(engine.claimConversion(strProject, "worker-case",
                                 capabilities("ANNOTATED_MULTIMODAL_V1"))
                  .m_nStatus == 204,
          "能力领取：能力值按精确匹配（大小写不同领不到）");
    checkUnclaimed("大小写不匹配");
    sp::Json jsWrongConverter = capabilities("annotated_multimodal_v1");
    jsWrongConverter["converters"] = sp::Json::array({{{"name", "lerobot-event-qc-v2"}}});
    check(engine.claimConversion(strProject, "worker-wrong-conv", jsWrongConverter).m_nStatus ==
              204,
          "能力领取：converter 按 name 精确匹配（相似名领不到）");
    sp::Json jsWrongSchema = capabilities("annotated_multimodal_v1");
    jsWrongSchema["report_schema_versions"] = sp::Json::array({"3"});
    check(engine.claimConversion(strProject, "worker-wrong-schema", jsWrongSchema).m_nStatus ==
              204,
          "能力领取：报告格式版本不匹配领不到（204）");
    checkUnclaimed("版本不匹配");
    check(!metaStateForTest(engine)
               ->getIdempotency(strProject, "claim/" + strTaskCap)
               .has_value(),
          "能力领取：不匹配不写领取幂等记录");

    // ② 匹配能力（cv=10 命令）：领取成功，attempts=1、worker_id 写入；第二个 Worker 得 204。
    const auto resMatch =
        engine.claimConversion(strProject, "worker-cap", capabilities("annotated_multimodal_v1"));
    check(resMatch.m_nStatus == 200 &&
              resMatch.m_jsBody.value("state", std::string()) == "RUNNING" &&
              resMatch.m_jsBody.value("worker_id", std::string()) == "worker-cap",
          "能力领取：匹配能力领取成功（200，RUNNING）");
    const sp::Json jsClaimed = taskOf(strTaskCap);
    check(jsClaimed.value("attempts", -1) == 1 &&
              jsClaimed.value("worker_id", std::string()) == "worker-cap",
          "能力领取：领取写入 attempts=1 与 worker_id");
    check(engine.claimConversion(strProject, "worker-second",
                                 capabilities("annotated_multimodal_v1"))
                  .m_nStatus == 204,
          "能力领取：同一任务已被领取时其他 Worker 得 204");

    // ③ 旧任务：无 required_capabilities 时旧命令仍可领取（attempts=1）。
    const std::string strTaskLegacy = "task-legacy";
    seedTask(strTaskLegacy, sp::Json::object());
    const auto resLegacyClaim = engine.claimConversion(strProject, "worker-old");
    check(resLegacyClaim.m_nStatus == 200 &&
              resLegacyClaim.m_jsBody.value("worker_id", std::string()) == "worker-old",
          "能力领取：旧任务对无能力声明的旧 Worker 仍可领取（200）");
    check(taskOf(strTaskLegacy).value("attempts", -1) == 1,
          "能力领取：旧任务领取后 attempts=1");

    // ④ apply 层伪造：旧命令直接 claim 带能力要求的任务 → capability_mismatch，任务不变；
    //    v2 命令声明不匹配同样被拒，匹配时放行。
    const std::string strTaskForged = "task-cap-forged";
    seedTask(strTaskForged, {{"required_capabilities", jsRequired}});
    const sp::Json jsForged = applied(applyCommandForTest(
        engine, cmd::encodeClaimConversion(strProject, strTaskForged, "worker-forged", "{}")));
    check(!jsForged.value("ok", true) &&
              jsForged.value("code", std::string()) == "capability_mismatch",
          "能力领取：apply 拒绝旧命令领取带能力要求的任务（capability_mismatch）");
    const sp::Json jsForgedStored = taskOf(strTaskForged);
    check(jsForgedStored.value("state", std::string()) == "QUEUED" &&
              jsForgedStored.value("attempts", -1) == 0 &&
              !metaStateForTest(engine)
                   ->getIdempotency(strProject, "claim/" + strTaskForged)
                   .has_value(),
          "能力领取：apply 拒绝后任务不变、不写幂等记录");
    const sp::Json jsV2Wrong = applied(applyCommandForTest(
        engine, cmd::encodeClaimConversionV2(strProject, strTaskForged, "worker-forged", "{}",
                                             capabilities("annotated_multimodal_v2"))));
    check(jsV2Wrong.value("code", std::string()) == "capability_mismatch",
          "能力领取：v2 命令能力不匹配时 apply 同样拒绝");
    const sp::Json jsV2Ok = applied(applyCommandForTest(
        engine, cmd::encodeClaimConversionV2(strProject, strTaskForged, "worker-forged", "{}",
                                             capabilities("annotated_multimodal_v1"))));
    check(jsV2Ok.value("ok", false), "能力领取：v2 命令能力匹配时 apply 放行");

    // ⑤ 空列表与 converter 版本边界：required 的空列表不构成条目要求，但键存在仍要求显式
    //    声明能力；任务给出 converter version 时精确比较。
    const std::string strTaskEmpty = "task-cap-empty";
    seedTask(strTaskEmpty,
             {{"required_capabilities",
               sp::Json{{"converter", "lerobot-event-qc"},
                        {"modes", sp::Json::array()},
                        {"report_schema_versions", sp::Json::array()},
                        {"qc_rule_versions", sp::Json::array()},
                        {"extractor_versions", sp::Json::array()}}}});
    check(engine.claimConversion(strProject, "worker-empty-caps", sp::Json::object()).m_nStatus ==
              204,
          "能力领取：空列表不构成条目要求，但未声明 converters 仍领不到");
    check(engine.claimConversion(strProject, "worker-old-empty", sp::Json()).m_nStatus == 204,
          "能力领取：required 键存在时未声明能力仍然领不到");
    const sp::Json jsOnlyConverter = {
        {"converters", sp::Json::array({{{"name", "lerobot-event-qc"}}})}};
    check(engine.claimConversion(strProject, "worker-only-converter", jsOnlyConverter).m_nStatus ==
              200,
          "能力领取：空 required 列表不要求 Worker 声明对应字段");
    const std::string strTaskVersion = "task-cap-version";
    seedTask(strTaskVersion,
             {{"required_capabilities",
               sp::Json{{"converter",
                         sp::Json{{"name", "lerobot-event-qc"}, {"version", "0.4.0"}}}}}});
    const sp::Json jsVersionOk = {
        {"converters",
         sp::Json::array({{{"name", "lerobot-event-qc"}, {"version", "0.4.0"}}})}};
    const sp::Json jsVersionBad = {
        {"converters",
         sp::Json::array({{{"name", "lerobot-event-qc"}, {"version", "0.5.0"}}})}};
    check(engine.claimConversion(strProject, "worker-ver-bad", jsVersionBad).m_nStatus == 204,
          "能力领取：任务要求 converter 版本时版本不符领不到");
    check(engine.claimConversion(strProject, "worker-ver-ok", jsVersionOk).m_nStatus == 200,
          "能力领取：任务要求 converter 版本且相符时领取成功");

    // ⑥ 命令形状与登记：v2 是独立 op、cv=10；旧 op 最低版本仍为基线。
    const sp::Json jsCmd = sp::parseJsonStrict(
        cmd::encodeClaimConversionV2(strProject, strTaskCap, "worker-x", "{}",
                                     capabilities("annotated_multimodal_v1")),
        "claim_v2");
    check(jsCmd.value("op", std::string()) == cmd::kClaimConversionV2 &&
              jsCmd.value("cv", 0ULL) == cmd::kClaimConversionCapabilityCommandVersion &&
              jsCmd.contains("capabilities"),
          "能力领取：v2 命令 op=claim_conversion_v2、cv=10 且携带 capabilities");
    check(cmd::minimumCommandVersionForOp(cmd::kClaimConversionV2) ==
                  cmd::kClaimConversionCapabilityCommandVersion &&
              cmd::minimumCommandVersionForOp(cmd::kClaimConversion) ==
                  cmd::kCommandVersionBaseline,
          "能力领取：登记表 cv=10，旧 claim_conversion 仍为基线 cv=1");
    engine.stop();
}


// cv26 成功转换：事实与任务同批写 outbox；feature 开启但缺事实时拒绝，关闭时保持旧行为。
void testConversionLineageOutboxCv26(const fs::path &pathRoot) {
    using namespace sp::engine;
    using sp::Json;
    fs::remove_all(pathRoot / "conv-lineage-outbox");
    sp::Config config = makeEngineConfig(pathRoot / "conv-lineage-outbox");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "cv26 转换血缘：引擎启动");
    waitEngineLeader(engine, "cv26 转换血缘");

    const std::string strProject = "proj-cv26-lineage";
    const std::string strResultId(32, 'a');
    const std::string strSourceId(32, 'b');
    const std::string strResultDigest(64, 'c');
    const std::string strSourceDigest(64, 'd');
    const std::string strReportSha(64, 'e');
    const std::string strReportBlobId(32, 'f');
    const std::string strWorker = "worker-cv26";
    const std::string strCompleted = "2026-11-30T00:00:00Z";

    auto seedPackageWithState = [&](const std::string &strId, const std::string &strDigest,
                                    bool bWithReport, const std::string &strState) {
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strId, pkgMetaJson(strProject, strId, 1)));
        Json vEntries = Json::array();
        if (bWithReport) {
            // 真实 SET Manifest 形状：客户端只传 path/role/blob_id，不写 sha256。
            vEntries.push_back(Json{{"path", "conversion/report.json"},
                                    {"role", "raw"},
                                    {"blob_id", strReportBlobId},
                                    {"size_bytes", uint64_t{10}}});
            ObjectRecord object;
            object.m_strObjectId = strReportBlobId;
            object.m_strTenant = strProject;
            object.m_u64Size = 10;
            object.m_u32ChunkCount = 0;
            object.m_u64Version = 1;
            object.m_eState = ObjectState::kCommitted;
            object.m_strSha256 = strReportSha;
            (void)engine.metaForTest().putObject(object);
        }
        const Json jsVersion = {
            {"package_id", strId},
            {"version", uint64_t{1}},
            {"state", strState},
            {"expected_parent_version", uint64_t{0}},
            {"created_at", "2026-11-30T00:00:00Z"},
            {"published_at", "2026-11-30T00:00:00Z"},
            {"manifest_digest", strDigest},
            {"manifest", {{"metadata", Json::object()}, {"entries", vEntries}}}};
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(strId, 1, sp::dumpJson(jsVersion)));
    };
    auto seedPackage = [&](const std::string &strId, const std::string &strDigest,
                           bool bWithReport) {
        seedPackageWithState(strId, strDigest, bWithReport, "PUBLISHED");
    };
    seedPackage(strResultId, strResultDigest, true);
    seedPackage(strSourceId, strSourceDigest, false);

    auto makeConversionFact = [&]() {
        const Json jsSubject = {{"kind", "package"},
                                {"id", strResultId},
                                {"version", uint64_t{1}},
                                {"digest", strResultDigest}};
        const Json jsSourceRef = {{"package_id", strResultId},
                                  {"version", uint64_t{1}},
                                  {"manifest_digest", strResultDigest}};
        const Json jsFrom = {{"kind", "package"},
                             {"id", strSourceId},
                             {"version", uint64_t{1}},
                             {"digest", strSourceDigest}};
        return Json{
            {"schema_version", 1},
            {"record_type", "platform_conversion"},
            {"native_id", "platform_conversion/" + strResultId + "/v1/completed"},
            {"subject", jsSubject},
            {"source_ref", jsSourceRef},
            {"native_ref", nullptr},
            {"source",
             {{"path", "conversion/report.json"},
              {"sha256", strReportSha},
              {"locator", {{"kind", "json_pointer"}, {"value", ""}}}}},
            {"links", Json::array({Json{{"type", "converted_to"},
                                        {"from", jsFrom},
                                        {"to", jsSubject},
                                        {"scope", "RECORD"},
                                        {"input_roles", Json::array()}}})},
            {"gaps", Json::array()}};
    };
    auto seedTask = [&](const std::string &strTask) {
        Json jsTask = sp::parseJsonStrict(
            conversionRecordJson(strProject, strTask, "RUNNING", strWorker, false,
                                 1780200000000, 10),
            "conversion task");
        jsTask["source_package_id"] = strSourceId;
        jsTask["source_version"] = uint64_t{1};
        (void)applyCommandForTest(engine,
                                  cmd::encodePutConversion(strTask, sp::dumpJson(jsTask)));
    };
    auto transition = [&](const std::string &strTask, const Json &vFacts) {
        const Json jsNext = {{"task_id", strTask},
                             {"project_id", strProject},
                             {"state", "SUCCEEDED"},
                             {"worker_id", strWorker},
                             {"progress", uint64_t{100}},
                             {"result_package_id", strResultId},
                             {"result_version", uint64_t{1}},
                             {"completed_at", strCompleted}};
        return sp::parseJsonStrict(
            applyCommandForTest(
                engine, cmd::encodeTransitionConversion(
                            strProject, strTask, sp::dumpJson(jsNext), false, -1,
                            std::string(), -1, false, false, vFacts,
                            cmd::kStateConsistencyCommandVersion)),
            "cv26 transition");
    };

    lineage::LineageStore store(engine.metaForTest());
    uint64_t u64Revision = 0;
    check(store.writeFeature(true, 0, u64Revision), "cv26 转换血缘：功能开关开启");
    const Json jsFact = makeConversionFact();
    const std::string strOutboxId = sp::sha256Hex(sp::canonicalJson(jsFact)).substr(0, 32);
    const std::string strOutboxKey = "lineage/outbox/" +
                                     encodeSegment(strProject) + "/" + strOutboxId;

    // 1) 成功转换携带事实：任务与 outbox 同批可见。
    const std::string strTaskOk = "task-cv26-ok";
    seedTask(strTaskOk);
    const Json jsOk = transition(strTaskOk, Json::array({jsFact}));
    check(jsOk.value("ok", false), "cv26 转换血缘：携带事实的成功流转受理");
    check(sp::parseJsonStrict(conversionRawForTest(engine, strTaskOk).value_or("{}"), "task")
                  .value("state", std::string()) == "SUCCEEDED",
          "cv26 转换血缘：任务推进到 SUCCEEDED");
    check(engine.metaForTest().getGeneric(MetaState::cfMeta(), strOutboxKey).has_value(),
          "cv26 转换血缘：outbox 与任务同批落盘");
    check(sp::parseJsonStrict(
              engine.metaForTest().getGeneric(MetaState::cfMeta(), strOutboxKey)
                  .value_or("{}"),
              "outbox")
                  .value("outbox_id", std::string()) == strOutboxId,
          "cv26 转换血缘：outbox 条目带稳定 outbox_id");

    // 2) feature 已开启但成功流转没有事实：拒绝，任务保持 RUNNING。
    const std::string strTaskMissing = "task-cv26-missing";
    seedTask(strTaskMissing);
    const Json jsMissing = transition(strTaskMissing, Json::array());
    check(!jsMissing.value("ok", false) &&
              jsMissing.value("code", std::string()) == "lineage_projection_required",
          "cv26 转换血缘：有报告但缺 conversion 事实被拒（可重试门）");
    check(sp::parseJsonStrict(conversionRawForTest(engine, strTaskMissing).value_or("{}"), "task")
                  .value("state", std::string()) == "RUNNING",
          "cv26 转换血缘：拒绝不留半成品任务状态");

    // 3) feature 关闭：cv26 成功流转仍可提交，但不要求事实。
    uint64_t u64RevisionOff = 0;
    check(store.writeFeature(false, u64Revision, u64RevisionOff),
          "cv26 转换血缘：功能开关关闭");
    const std::string strTaskOff = "task-cv26-off";
    seedTask(strTaskOff);
    const Json jsOff = transition(strTaskOff, Json::array());
    check(jsOff.value("ok", false), "cv26 转换血缘：feature 关闭时无事实成功流转保持旧行为");

    // 4) 合法普通转换：结果版本同项目且 PUBLISHED，但没有可选 conversion/report.json。
    //    权威 Manifest 证明无适用 report 时应正常成功且不伪造 conversion 事实。
    uint64_t u64RevisionNoReport = 0;
    check(store.writeFeature(true, u64RevisionOff, u64RevisionNoReport),
          "cv26 转换血缘：重新开启 feature 以验证无报告兼容");
    const std::string strNoReportId(32, '6');
    const std::string strNoReportDigest(64, '7');
    seedPackage(strNoReportId, strNoReportDigest, false);
    const std::string strTaskNoReport = "task-cv26-no-report";
    seedTask(strTaskNoReport);
    const Json jsNoReportNext = {
        {"task_id", strTaskNoReport},
        {"project_id", strProject},
        {"state", "SUCCEEDED"},
        {"worker_id", strWorker},
        {"progress", uint64_t{100}},
        {"source_package_id", strSourceId},
        {"source_version", uint64_t{1}},
        {"result_package_id", strNoReportId},
        {"result_version", uint64_t{1}},
        {"completed_at", strCompleted}};
    const Json jsNoReportApplied = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeTransitionConversion(
                        strProject, strTaskNoReport, sp::dumpJson(jsNoReportNext), false, -1,
                        std::string(), -1, false, false, Json::array(),
                        cmd::kStateConsistencyCommandVersion)),
        "no-report transition");
    check(jsNoReportApplied.value("ok", false),
          "cv26 转换血缘：无 conversion/report.json 的合法转换可成功");
    check(sp::parseJsonStrict(
              conversionRawForTest(engine, strTaskNoReport).value_or("{}"), "task")
                  .value("state", std::string()) == "SUCCEEDED",
          "cv26 转换血缘：无报告转换推进到 SUCCEEDED 且不伪造成事实");

    // 5) QC 成功：platform_qc 事实固定到 QC 结果/报告/标注来源，并与任务同批写 outbox。
    uint64_t u64RevisionQc = 0;
    check(store.writeFeature(true, u64RevisionNoReport, u64RevisionQc),
          "cv26 转换血缘：保持 feature 开启以验证 QC 事实");
    const std::string strQcId(32, '1');
    const std::string strAnnId(32, '2');
    const std::string strQcDigest(64, '3');
    const std::string strAnnDigest(64, '4');
    const std::string strQcReportSha(64, '5');
    seedPackage(strQcId, strQcDigest, false);
    seedPackage(strAnnId, strAnnDigest, false);
    const std::string strTaskQc = "task-cv26-qc";
    {
        Json jsTask = sp::parseJsonStrict(
            conversionRecordJson(strProject, strTaskQc, "RUNNING", strWorker, false,
                                 1780200000000, 10),
            "qc conversion task");
        jsTask["source_package_id"] = strAnnId;
        jsTask["source_version"] = uint64_t{1};
        (void)applyCommandForTest(engine,
                                  cmd::encodePutConversion(strTaskQc, sp::dumpJson(jsTask)));
    }
    const Json jsQcSubject = {{"kind", "qc"},
                              {"id", strQcId},
                              {"version", uint64_t{1}},
                              {"episode_index", uint64_t{0}},
                              {"digest", strQcDigest}};
    const Json jsQcSourceRef = {{"package_id", strQcId},
                                {"version", uint64_t{1}},
                                {"manifest_digest", strQcDigest}};
    const Json jsQcAnnotation = {{"kind", "annotation"},
                                 {"id", strAnnId},
                                 {"version", uint64_t{1}},
                                 {"episode_index", uint64_t{0}},
                                 {"digest", strAnnDigest}};
    const Json jsQcFact = {
        {"schema_version", 1},
        {"record_type", "platform_qc"},
        {"native_id", "platform_qc/" + strQcId + "/v1/episode/0/completed"},
        {"subject", jsQcSubject},
        {"source_ref", jsQcSourceRef},
        {"native_ref", nullptr},
        {"source",
         {{"path", "qc/episodes/000000.json"},
          {"sha256", strQcReportSha},
          {"locator", {{"kind", "json_pointer"}, {"value", ""}}}}},
        {"links", Json::array({Json{{"type", "checked_by"},
                                    {"from", jsQcAnnotation},
                                    {"to", jsQcSubject},
                                    {"scope", "RECORD"},
                                    {"input_roles", Json::array()}}})},
        {"gaps", Json::array()}};
    const Json jsQcNext = {
        {"task_id", strTaskQc},
        {"project_id", strProject},
        {"state", "SUCCEEDED"},
        {"worker_id", strWorker},
        {"progress", uint64_t{100}},
        {"source_package_id", strAnnId},
        {"source_version", uint64_t{1}},
        {"result_package_id", strQcId},
        {"result_version", uint64_t{1}},
        {"completed_at", strCompleted},
        {"quality_result",
         {{"decision", "PASS"},
          {"qc_ref",
           {{"package_id", strQcId},
            {"version", uint64_t{1}},
            {"episode_index", uint64_t{0}},
            {"source_package_id", strAnnId},
            {"source_version", uint64_t{1}},
            {"annotation_digest", strAnnDigest},
            {"report_sha256", strQcReportSha}}}}}};
    const Json jsQcApplied = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeTransitionConversion(
                        strProject, strTaskQc, sp::dumpJson(jsQcNext), false, -1,
                        std::string(), -1, false, false, Json::array({jsQcFact}),
                        cmd::kStateConsistencyCommandVersion)),
        "qc transition");
    check(jsQcApplied.value("ok", false), "cv26 转换血缘：QC 成功携带已固定 platform_qc 事实");
    const std::string strQcOutboxId =
        sp::sha256Hex(sp::canonicalJson(jsQcFact)).substr(0, 32);
    check(engine.metaForTest()
              .getGeneric(MetaState::cfMeta(),
                          "lineage/outbox/" + encodeSegment(strProject) + "/" +
                              strQcOutboxId)
              .has_value(),
          "cv26 转换血缘：QC outbox 与任务同批落盘");

    // 6) 源版本墓碑（DELETED/PURGED）但保留固定 manifest digest：不得永久 503。
    const std::string strTombSourceId(32, 'c');
    const std::string strTombSourceDigest(64, 'd');
    const std::string strTombResultId(32, 'e');
    const std::string strTombResultDigest(64, 'f');
    seedPackageWithState(strTombSourceId, strTombSourceDigest, false, "DELETED");
    seedPackageWithState(strTombResultId, strTombResultDigest, true, "PUBLISHED");
    const std::string strTaskTomb = "task-cv26-tombstone";
    {
        Json jsTask = sp::parseJsonStrict(
            conversionRecordJson(strProject, strTaskTomb, "RUNNING", strWorker, false,
                                 1780200000000, 10),
            "tombstone conversion task");
        jsTask["source_package_id"] = strTombSourceId;
        jsTask["source_version"] = uint64_t{1};
        (void)applyCommandForTest(engine,
                                  cmd::encodePutConversion(strTaskTomb, sp::dumpJson(jsTask)));
    }
    const Json jsTombSubject = {{"kind", "package"},
                                {"id", strTombResultId},
                                {"version", uint64_t{1}},
                                {"digest", strTombResultDigest}};
    const Json jsTombFact = {
        {"schema_version", 1},
        {"record_type", "platform_conversion"},
        {"native_id", "platform_conversion/" + strTombResultId + "/v1/completed"},
        {"subject", jsTombSubject},
        {"source_ref",
         {{"package_id", strTombResultId},
          {"version", uint64_t{1}},
          {"manifest_digest", strTombResultDigest}}},
        {"native_ref", nullptr},
        {"source",
         {{"path", "conversion/report.json"},
          {"sha256", strReportSha},
          {"locator", {{"kind", "json_pointer"}, {"value", ""}}}}},
        {"links", Json::array({Json{{"type", "converted_to"},
                                    {"from",
                                     {{"kind", "package"},
                                      {"id", strTombSourceId},
                                      {"version", uint64_t{1}},
                                      {"digest", strTombSourceDigest}}},
                                    {"to", jsTombSubject},
                                    {"scope", "RECORD"},
                                    {"input_roles", Json::array()}}})},
        {"gaps", Json::array()}};
    const Json jsTombNext = {
        {"task_id", strTaskTomb},
        {"project_id", strProject},
        {"state", "SUCCEEDED"},
        {"worker_id", strWorker},
        {"progress", uint64_t{100}},
        {"source_package_id", strTombSourceId},
        {"source_version", uint64_t{1}},
        {"result_package_id", strTombResultId},
        {"result_version", uint64_t{1}},
        {"completed_at", strCompleted}};
    const Json jsTombApplied = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeTransitionConversion(
                        strProject, strTaskTomb, sp::dumpJson(jsTombNext), false, -1,
                        std::string(), -1, false, false, Json::array({jsTombFact}),
                        cmd::kStateConsistencyCommandVersion)),
        "tombstone transition");
    check(jsTombApplied.value("ok", false),
          "cv26 转换血缘：源版本墓碑但保留固定摘要时转换可成功");
    check(engine.metaForTest()
              .getGeneric(MetaState::cfMeta(),
                          "lineage/outbox/" + encodeSegment(strProject) + "/" +
                              sp::sha256Hex(sp::canonicalJson(jsTombFact)).substr(0, 32))
              .has_value(),
          "cv26 转换血缘：墓碑来源转换事实同批写 outbox");

    // 7) 真正缺固定源证据：带未验证 converted_to 链接必须拒绝；显式 gap 才允许。
    const std::string strMissingSourceId(32, '0');
    const std::string strNoEvidenceResultId(32, '4');
    const std::string strNoEvidenceDigest(64, '5');
    seedPackage(strNoEvidenceResultId, strNoEvidenceDigest, true);
    const auto seedNoEvidenceTask = [&](const std::string &strTask) {
        Json jsTask = sp::parseJsonStrict(
            conversionRecordJson(strProject, strTask, "RUNNING", strWorker, false,
                                 1780200000000, 10),
            "no-evidence conversion task");
        jsTask["source_package_id"] = strMissingSourceId;
        jsTask["source_version"] = uint64_t{1};
        (void)applyCommandForTest(engine,
                                  cmd::encodePutConversion(strTask, sp::dumpJson(jsTask)));
    };
    const Json jsNoEvidenceSubject = {{"kind", "package"},
                                      {"id", strNoEvidenceResultId},
                                      {"version", uint64_t{1}},
                                      {"digest", strNoEvidenceDigest}};
    const Json jsNoEvidenceBase = {
        {"schema_version", 1},
        {"record_type", "platform_conversion"},
        {"native_id", "platform_conversion/" + strNoEvidenceResultId + "/v1/completed"},
        {"subject", jsNoEvidenceSubject},
        {"source_ref",
         {{"package_id", strNoEvidenceResultId},
          {"version", uint64_t{1}},
          {"manifest_digest", strNoEvidenceDigest}}},
        {"native_ref", nullptr},
        {"source",
         {{"path", "conversion/report.json"},
          {"sha256", strReportSha},
          {"locator", {{"kind", "json_pointer"}, {"value", ""}}}}},
        {"gaps", Json::array()}};
    const Json jsNoEvidenceNext = {
        {"task_id", "task-cv26-no-evidence-bad"},
        {"project_id", strProject},
        {"state", "SUCCEEDED"},
        {"worker_id", strWorker},
        {"progress", uint64_t{100}},
        {"source_package_id", strMissingSourceId},
        {"source_version", uint64_t{1}},
        {"result_package_id", strNoEvidenceResultId},
        {"result_version", uint64_t{1}},
        {"completed_at", strCompleted}};
    seedNoEvidenceTask("task-cv26-no-evidence-bad");
    Json jsFalseFact = jsNoEvidenceBase;
    jsFalseFact["links"] = Json::array({Json{{"type", "converted_to"},
                                             {"from",
                                              {{"kind", "package"},
                                               {"id", strMissingSourceId},
                                               {"version", uint64_t{1}},
                                               {"digest", std::string(64, 'a')}}},
                                             {"to", jsNoEvidenceSubject},
                                             {"scope", "RECORD"},
                                             {"input_roles", Json::array()}}});
    const Json jsFalseApplied = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeTransitionConversion(
                        strProject, "task-cv26-no-evidence-bad", sp::dumpJson(jsNoEvidenceNext),
                        false, -1, std::string(), -1, false, false, Json::array({jsFalseFact}),
                        cmd::kStateConsistencyCommandVersion)),
        "false link transition");
    check(!jsFalseApplied.value("ok", false) &&
              jsFalseApplied.value("code", std::string()) == "invalid_state",
          "cv26 转换血缘：来源不可用却伪造 converted_to 被拒");

    const std::string strNoEvidenceOkTask = "task-cv26-no-evidence-gap";
    seedNoEvidenceTask(strNoEvidenceOkTask);
    Json jsGapFact = jsNoEvidenceBase;
    jsGapFact["links"] = Json::array();
    jsGapFact["gaps"] = Json::array({Json{{"field", "converted_to.source_digest"},
                                          {"reason", "REFERENCE_MISSING"}}});
    Json jsGapNext = jsNoEvidenceNext;
    jsGapNext["task_id"] = strNoEvidenceOkTask;
    const Json jsGapApplied = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeTransitionConversion(
                        strProject, strNoEvidenceOkTask, sp::dumpJson(jsGapNext), false, -1,
                        std::string(), -1, false, false, Json::array({jsGapFact}),
                        cmd::kStateConsistencyCommandVersion)),
        "gap transition");
    check(jsGapApplied.value("ok", false),
          "cv26 转换血缘：确认来源不可用时显式 gap 允许成功");

    // 7.1) 成功转换的同批写在 applyBatch 注入失败时：任务与 outbox 都不得半写；
    //      同一日志索引重试完全相同的命令后，两者一起提交且 outbox 身份只产生一次。
    {
        const std::string strRetryTask = "task-cv26-retry";
        const std::string strRetryResultId(32, '8');
        const std::string strRetryResultDigest(64, '9');
        seedPackage(strRetryResultId, strRetryResultDigest, true);
        seedTask(strRetryTask);
        const Json jsRetrySubject = {{"kind", "package"},
                                     {"id", strRetryResultId},
                                     {"version", uint64_t{1}},
                                     {"digest", strRetryResultDigest}};
        Json jsRetryFact = jsFact;
        jsRetryFact["native_id"] =
            "platform_conversion/" + strRetryResultId + "/v1/completed";
        jsRetryFact["subject"] = jsRetrySubject;
        jsRetryFact["source_ref"] = Json{{"package_id", strRetryResultId},
                                         {"version", uint64_t{1}},
                                         {"manifest_digest", strRetryResultDigest}};
        jsRetryFact["links"] = Json::array(
            {Json{{"type", "converted_to"},
                  {"from",
                   {{"kind", "package"},
                    {"id", strSourceId},
                    {"version", uint64_t{1}},
                    {"digest", strSourceDigest}}},
                  {"to", jsRetrySubject},
                  {"scope", "RECORD"},
                  {"input_roles", Json::array()}}});
        const Json jsRetryNext = {
            {"task_id", strRetryTask},
            {"project_id", strProject},
            {"state", "SUCCEEDED"},
            {"worker_id", strWorker},
            {"progress", uint64_t{100}},
            {"result_package_id", strRetryResultId},
            {"result_version", uint64_t{1}},
            {"completed_at", strCompleted}};
        const std::string strRetryCmd =
            cmd::encodeTransitionConversion(
                strProject, strRetryTask, sp::dumpJson(jsRetryNext), false, -1,
                std::string(), -1, false, false, Json::array({jsRetryFact}),
                cmd::kStateConsistencyCommandVersion);
        const std::string strRetryOutboxId =
            sp::sha256Hex(sp::canonicalJson(jsRetryFact)).substr(0, 32);
        const std::string strRetryOutboxKey = "lineage/outbox/" +
                                              encodeSegment(strProject) + "/" +
                                              strRetryOutboxId;
        const std::string strOutboxPrefix =
            "lineage/outbox/" + encodeSegment(strProject) + "/";
        auto outboxCount = [&]() {
            return metaStateForTest(engine)
                ->scanGenericWithKeys(MetaState::cfMeta(), strOutboxPrefix)
                .size();
        };
        const size_t nOutboxBefore = outboxCount();
        const uint64_t u64RetryIndex = ++g_u64ApplyTestIndex;

        metaStateForTest(engine)->failNextBatchForTest();
        const Json jsRetryFailed = sp::parseJsonStrict(
            applyCommandForTest(engine, strRetryCmd, u64RetryIndex), "retry failure");
        check(!jsRetryFailed.value("ok", true) &&
                  jsRetryFailed.value("storage_failure", false),
              "cv26 转换血缘：注入批写失败按 storage_failure 拒绝");
        check(sp::parseJsonStrict(
                  conversionRawForTest(engine, strRetryTask).value_or("{}"), "task")
                      .value("state", std::string()) == "RUNNING",
              "cv26 转换血缘：批写失败后任务仍为 RUNNING（无半写终态）");
        check(!engine.metaForTest().getGeneric(MetaState::cfMeta(), strRetryOutboxKey)
                   .has_value(),
              "cv26 转换血缘：批写失败后原生 outbox 不存在");
        check(outboxCount() == nOutboxBefore,
              "cv26 转换血缘：批写失败不新增 outbox 条目");

        const Json jsRetryOk = sp::parseJsonStrict(
            applyCommandForTest(engine, strRetryCmd, u64RetryIndex), "retry success");
        check(jsRetryOk.value("ok", false),
              "cv26 转换血缘：同一日志索引重试相同命令成功");
        check(sp::parseJsonStrict(
                  conversionRawForTest(engine, strRetryTask).value_or("{}"), "task")
                      .value("state", std::string()) == "SUCCEEDED",
              "cv26 转换血缘：重试后任务与 outbox 同批提交");
        const auto optRetryOutbox =
            engine.metaForTest().getGeneric(MetaState::cfMeta(), strRetryOutboxKey);
        check(optRetryOutbox.has_value() &&
                  sp::parseJsonStrict(*optRetryOutbox, "retry outbox")
                          .value("outbox_id", std::string()) == strRetryOutboxId,
              "cv26 转换血缘：重试后 outbox 身份稳定");
        check(outboxCount() == nOutboxBefore + 1,
              "cv26 转换血缘：重试只产生一个 outbox 条目（身份仅一次）");

        // outbox ACK 幂等：同一 outbox_id 重复确认不新增键、也不改写已有确认形状。
        const Json jsAck = sp::parseJsonStrict(
            cmd::encodeLineageOutboxAck(strProject, Json::array({strRetryOutboxId})),
            "outbox ack");
        Json jsAckCmd = jsAck;
        jsAckCmd[lineage::kAuthField] = lineage::makeAuth(
            strProject, lineage::kActorInternal, std::string(), std::string(),
            std::string(), uint64_t{0}, int64_t{0});
        const std::string strAckCmd = sp::dumpJson(jsAckCmd);
        const Json jsAckFirst = applied(applyCommandForTest(engine, strAckCmd));
        const auto optAckFirst =
            engine.metaForTest().getGeneric(MetaState::cfMeta(), strRetryOutboxKey);
        const Json jsAckSecond = applied(applyCommandForTest(engine, strAckCmd));
        const auto optAckSecond =
            engine.metaForTest().getGeneric(MetaState::cfMeta(), strRetryOutboxKey);
        check(jsAckFirst.value("ok", false) && jsAckSecond.value("ok", false) &&
                  jsAckFirst.value("response", Json::object()).value("acked", 0) == 1 &&
                  jsAckSecond.value("response", Json::object()).value("acked", 0) == 1,
              "cv26 转换血缘：重复 ACK 同一 outbox_id 均成功且计数为 1");
        check(optAckFirst.has_value() && optAckSecond.has_value() &&
                  *optAckFirst == *optAckSecond,
              "cv26 转换血缘：重复 ACK 后 outbox 条目逐字节相同（ACK 幂等）");
        check(outboxCount() == nOutboxBefore + 1,
              "cv26 转换血缘：ACK 不新增 outbox 键");
    }

    // 8) 本地 feature 记录损坏：readFeature=false 必须按未施加的 storage failure 处理。
    (void)engine.metaForTest().putGeneric(MetaState::cfMeta(),
                                          lineage::LineageStore::featureKey(),
                                          sp::dumpJson(Json::array()));
    const std::string strTaskStorageFault = "task-cv26-feature-fault";
    seedTask(strTaskStorageFault);
    const Json jsStorageFault = transition(strTaskStorageFault, Json::array({jsFact}));
    check(jsStorageFault.value("storage_failure", false),
          "cv26 转换血缘：feature 读取失败按 storage_failure 不推进 apply");
    check(sp::parseJsonStrict(
              conversionRawForTest(engine, strTaskStorageFault).value_or("{}"), "task")
                  .value("state", std::string()) == "RUNNING",
          "cv26 转换血缘：storage failure 不写半成品任务");

    // 9) 编码器保留 op，显式 cv26 并携带 facts。
    const Json jsEncoded = sp::parseJsonStrict(
        cmd::encodeTransitionConversion(strProject, "task-encode", "{}", false, -1,
                                        std::string(), -1, false, false,
                                        Json::array({jsFact}),
                                        cmd::kStateConsistencyCommandVersion),
        "encoded transition");
    check(jsEncoded.value("op", std::string()) == cmd::kTransitionConversion &&
              jsEncoded.value("cv", uint64_t{0}) ==
                  cmd::kStateConsistencyCommandVersion &&
              jsEncoded.value("lineage_facts", Json::array()).size() == 1,
          "cv26 转换血缘：编码器保留 op、写 cv26 与 lineage_facts");
    engine.stop();
}

int runEngineConversionUnitTests(const fs::path &pathRoot) {
    testConversionTransitionFieldMerge(pathRoot);
    // 根据当前取消标记裁决失败终态。
    // §3.1 第 3/4 条：功能标记协议（meta CF、键缺失=未启用、v2/v3 快照往返）。
    testConversionCancelResolutionFlagProtocol(pathRoot);
    // §9 核心判据：当前 cancel_requested 裁决失败终态 + 鉴权先于改写 + 终态保护。
    testConversionCancelResolutionAdjudicatesFailure(pathRoot);
    // §9：租约回收不得把已请求取消的任务重新排队，取消后不再被领取。
    testConversionCancelLeaseRecoveryDoesNotRequeue(pathRoot);
    // §9：心跳只合并允许字段，不撤销取消、不改写既有终态。
    testConversionCancelHeartbeatKeepsCancelFlag(pathRoot);
    // §9 + §12.2：两节点从相同快照重放相同日志得到相同终态。
    testConversionCancelReplayDeterminismFromSnapshot(pathRoot);
    // §9：failConversion 的响应与指标按实际 CANCELED / FAILED 分类。
    testConversionFailResponseAndMetricsFollowActualState(pathRoot);
    // §5.1：能力感知领取（过滤、不消耗 attempts、apply 复核、旧任务兼容）。
    testConversionCapabilityClaim(pathRoot);
    // cv26：成功转换事实与任务同批写 outbox；缺事实时按 feature 状态拒绝/放行。
    testConversionLineageOutboxCv26(pathRoot);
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
    return runEngineConversionUnitTests(pathRoot) == 0 ? 0 : 1;
}
