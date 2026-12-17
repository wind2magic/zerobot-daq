/**
 * @file bootstrap.cpp
 * @brief 离线引导工具：项目、令牌、拓扑与修复命令的入队实现。
 *
 * 约束：
 *   - 改状态的命令只写入本节点管理队列，不直写 MetaState；节点启动后经 Raft 生效。
 *   - 命令信封来源固定 offline_queue，操作者与 admin_op_id 写死，重试仍是同一命令。
 *   - 引导入口是受信入口，可以读时钟；时间戳随命令携带，apply 不读时钟。
 *   - 复用引擎的 MetaState 与键布局，否则引导写入的记录服务端读不到。
 */

#include "engine/bootstrap.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "common/config.h"
#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/textutil.h"
#include "engine/command.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/raftlog.h"
#include "engine/webrecord.h"

namespace sp {
namespace engine {
namespace {

// 构造只带根路径的引导用配置。
//
// - 复用引擎的 MetaState：项目记录与令牌记录与运行时完全同构，
// 否则引导写入的数据服务端读不到，键布局或字段会不一致。
Config bootstrapConfig(const std::string &strRoot) {
    Config config;
    config.m_pathRoot = strRoot;
    return config;
}

// 当前毫秒时刻。引导入口是受信入口，可以读时钟；命令携带该时间戳，apply 不读时钟。
int64_t bootstrapNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// 构造离线管理命令信封。
//
// - 来源固定 offline_queue，操作者与 admin_op_id 写死，使重试仍是同一命令，
// 配合 adminop/ 去重。
// - 离线路径无人可登录，session_digest 为空，不做在线会话核验；
// apply 的 verifyAdminOperator 对 offline_queue 直接放行。
cmd::AdminEnvelope offlineEnvelope() {
    cmd::AdminEnvelope env;
    env.m_strAdminOpId = randomId() + randomId();  // 写死的随机去重键
    env.m_strOperatorUserId = "offline-queue";
    env.m_strSessionDigest.clear();
    env.m_strSource = cmd::kAdminSourceOfflineQueue;
    env.m_i64NowMs = bootstrapNowMs();
    return env;
}

// 把命令写入本节点队列。
//
// - 队列键为 admin_queue/<seq>，与 Raft 日志同库、独立键空间、不进快照。
// - 返回 0 成功；非 0 时 strError 已填。
// - 这是 bootstrap 系列改状态命令的唯一落点：命令不直写 MetaState，
// 节点启动后由消费器经 Raft 提交生效。
// - pvReceipts 非空时追加一条入队回执：序号是刚占用的 admin_queue 序号，
// admin_op_id 与 op 从写进队列的那份载荷里读回，保证与落地内容逐字一致，
// 否则重试对账会指向另一条命令。
// - 载荷解析失败不回执、也不算失败：命令已入队，回执只影响机器可读输出。
int enqueueAdminCommand(const std::string &strRoot, const std::string &strCommand,
                        std::string &strError,
                        std::vector<AdminQueueReceipt> *pvReceipts = nullptr) {
    try {
        RaftLog raftLog(bootstrapConfig(strRoot), "bootstrap");
        raftLog.open();
        const uint64_t u64Seq = raftLog.nextAdminQueueSeq();
        if (!raftLog.putAdminQueueEntry(u64Seq, strCommand)) {
            strError = "管理命令入队落盘失败（请确认磁盘可写）";
            raftLog.close();
            return 1;
        }
        if (pvReceipts != nullptr) {
            AdminQueueReceipt receipt;
            receipt.m_u64Seq = u64Seq;
            try {
                const Json jsCommand = parseJsonStrict(strCommand, "admin command");
                receipt.m_strAdminOpId = jsCommand.value("admin_op_id", std::string());
                receipt.m_strAction = jsCommand.value("op", std::string());
            } catch (const std::exception &) {
                // 载荷不可解析：只回执序号（op/id 留空），不影响入队结果。
            }
            pvReceipts->push_back(std::move(receipt));
        }
        raftLog.close();
        return 0;
    } catch (const std::exception &errorException) {
        strError = std::string("管理命令入队失败（无法打开本节点 Raft 库，请确认服务已停止）: ") +
                   errorException.what();
        return 1;
    }
}

// 从令牌键 token/<len>:<digest> 中取出 digest，长度前缀是 encodeSegment 的编码。
std::string digestFromTokenKey(const std::string &strKey) {
    const std::string strPrefix(kPrefixToken);
    if (strKey.size() <= strPrefix.size() || strKey.compare(0, strPrefix.size(), strPrefix) != 0) {
        return std::string();
    }
    const std::string strSeg = strKey.substr(strPrefix.size());
    const size_t nColon = strSeg.find(':');
    if (nColon == std::string::npos) {
        return std::string();
    }
    return strSeg.substr(nColon + 1);
}

// 读取项目记录，新键 project/<id> 优先。
//
// - 过渡期回退旧键 package/<id>/meta，仅当值仍是项目记录：含 project_name 且无 package_id。
// - 只读命令与运行时的存在性判定共用本函数；本文件的写路径不直写 MetaState。

}  // namespace

int bootstrapTopology(const Config &config, const std::string &strAction,
                      const std::vector<std::string> &vBaseNodes,
                      const std::vector<std::string> &vTargetNodes,
                      const std::string &strTaskId, std::string &strOut, std::string &strError) {
    try {
        InstanceLock lkInstance(config.m_pathRoot / "instance.lock");
        MetaState meta(config, config.m_strNodeId);
        meta.openReadOnly();
        const auto optState = meta.getGeneric("placement", "state/placement_v1");
        Json jsState = optState.has_value() ? parseJsonStrict(*optState) :
            Json{{"epoch", 0ULL}, {"state", "UNINITIALIZED"}, {"nodes", vBaseNodes}};
        if (strAction == "placement-status") {
            const auto pageRetire = meta.scanGenericWithKeysFrom("placement", "retire/", "", 200);
            if (pageRetire.m_bError) throw std::runtime_error("退休任务查询失败");
            jsState["retire_pending_sample"] = pageRetire.m_vEntries.size();
            jsState["retire_pending_truncated"] = pageRetire.m_bTruncated;
            strOut = dumpJson(jsState);
            return 0;
        }
        if (strAction == "repair-status") {
            // 运维查询分页，避免数十万任务一次载入 CLI。
            const auto page = meta.scanGenericWithKeysFrom("tasks", "task/", strTaskId, 200);
            if (page.m_bError) throw std::runtime_error("修复任务查询失败");
            Json jsTasks = Json::array();
            for (const auto &entry : page.m_vEntries) {
                const Json jsTask = parseJsonStrict(entry.m_strValue);
                if (jsTask.value("kind", "") == "repair") jsTasks.push_back(jsTask);
            }
            strOut = dumpJson({{"items", jsTasks}, {"next_cursor", page.m_bTruncated && !page.m_vEntries.empty()
                ? Json(page.m_vEntries.back().m_strKey) : Json(nullptr)}});
            return 0;
        }
        Json jsCommand;
        if (strAction == "placement-migrate") {
            const auto vNodes = optState.has_value() ? jsState.at("nodes").get<std::vector<std::string>>() : vBaseNodes;
            if (vNodes.empty() || vTargetNodes.size() < static_cast<size_t>(kReplicaCount)) {
                throw std::runtime_error("首次迁移须提供 base-nodes；目标须至少三个节点");
            }
            RaftLog log(config, config.m_strNodeId);
            log.open();
            const auto conf = log.confState();
            if (!conf.m_bSeeded || conf.m_u64ConfIndex != conf.m_u64CommittedIndex) throw std::runtime_error("缺少稳定的已提交成员配置");
            for (const auto &strNode : vTargetNodes) {
                if (std::find(conf.m_vVoters.begin(), conf.m_vVoters.end(), strNode) == conf.m_vVoters.end()) {
                    throw std::runtime_error("目标节点须先 promote 为 voter");
                }
            }
            log.close();
            jsCommand = {{"op", "placement_begin"}, {"nodes", vNodes}, {"target_nodes", vTargetNodes},
                         {"expected_epoch", jsState.at("epoch")}, {"expected_conf_index", conf.m_u64CommittedIndex}};
        } else if (strAction == "repair-retry" || strAction == "repair-cancel") {
            const auto optTask = meta.getGeneric("tasks", keyTask(strTaskId));
            if (!optTask.has_value()) throw std::runtime_error("修复任务不存在");
            const Json jsTask = parseJsonStrict(*optTask);
            jsCommand = {{"op", "repair_control"}, {"task_id", strTaskId},
                         {"action", strAction == "repair-retry" ? "retry" : "cancel"},
                         {"expected_state", jsTask.at("state")}, {"now_ms", bootstrapNowMs()}};
        } else throw std::runtime_error("未知拓扑操作");
        meta.close();
        jsCommand = cmd::withAdminEnvelopeVersion(std::move(jsCommand), offlineEnvelope(), 5);
        std::vector<AdminQueueReceipt> vReceipts;
        if (enqueueAdminCommand(config.m_pathRoot.string(), dumpJson(cmd::withCommandVersion(jsCommand)),
                                strError, &vReceipts) != 0) return 1;
        strOut = dumpJson({{"status", "queued"}, {"admin_op_id", jsCommand.at("admin_op_id")},
                          {"seq", vReceipts.at(0).m_u64Seq}});
        return 0;
    } catch (const std::exception &errorOperation) {
        strError = errorOperation.what();
        return 1;
    }
}

int bootstrapCreateProject(const std::string &strRoot, const std::string &strName,
                            std::string &strProjectId, std::string &strError,
                            const std::string &strOptProjectId, std::string *pstrWarning,
                            std::vector<AdminQueueReceipt> *pvReceipts) {
    if (strName.empty()) {
        strError = "项目名不能为空";
        return 1;
    }
    // 项目 ID 与运行时一致：128 位随机 ID 的 32 位十六进制。多节点部署传入显式 ID，
    // 使各节点生成同一条命令（否则各节点项目列表不一致）。
    strProjectId = strOptProjectId.empty() ? randomId() : strOptProjectId;
    if (strProjectId.size() != 32) {
        strError = "项目 ID 必须是 32 位十六进制";
        return 1;
    }
    // 命令写 project/<seg>，与 apply 内 putProject 同键空间；不直写本地 MetaState。
    const std::string strCommand =
        cmd::encodeCreateProject(strProjectId, strName, offlineEnvelope());
    if (enqueueAdminCommand(strRoot, strCommand, strError, pvReceipts) != 0) {
        return 1;
    }
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}

int bootstrapIssueToken(const std::string &strRoot, const std::string &strProjectId,
                         bool bCanWrite, std::string &strToken, std::string &strError,
                         const std::string &strOptToken, std::string *pstrWarning,
                         std::vector<AdminQueueReceipt> *pvReceipts) {
    if (strProjectId.size() != 32) {
        strError = "项目 ID 必须是 32 位十六进制";
        return 1;
    }
    // 令牌按摘要存储：多节点必须用同一明文令牌引导，摘要才是同一键。明文只在引导进程与
    // 调用方之间传递，绝不写入命令/adminop/审计/日志——命令只携带 SHA-256 摘要与元数据。
    strToken = strOptToken.empty() ? randomToken() : strOptToken;
    // 明文形状与 randomToken() 一致（64 位小写十六进制）：HTTP 接入层剥离 Bearer 后只接受
    // 0-9a-f，接受任意明文会产出"签发成功却永远 401"的令牌，也没有熵下限。显式令牌允许
    // 调用方传入，但必须同形；鉴权侧保持宽松（只要求 hex 字符）以兼容存量令牌。
    if (!isHexSha256(strToken)) {
        strToken.clear();  // 拒绝不留明文：调用方拿到空值就不会把不可用令牌当结果输出
        strError = "令牌必须是 64 位小写十六进制（0-9a-f）";
        return 1;
    }
    const std::string strDigest = tokenDigest(strToken);
    // issued_at 由引导入口（受信）填入：apply 不读时钟；撤销水位按它比较。
    const Json jsToken = {{"project_id", strProjectId},
                          {"can_write", bCanWrite ? 1 : 0},
                          {"issued_at", bootstrapNowMs()}};
    const std::string strCommand =
        cmd::encodePutTokenAdmin(strDigest, dumpJson(jsToken), offlineEnvelope());
    if (enqueueAdminCommand(strRoot, strCommand, strError, pvReceipts) != 0) {
        return 1;
    }
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}

int bootstrapListTokens(const std::string &strRoot, const std::string &strProjectId,
                         std::string &strOut, std::string &strError) {
    try {
        MetaState state(bootstrapConfig(strRoot), "bootstrap");
        state.open();
        std::ostringstream ossOut;
        for (const std::string &strJson : state.listTokens()) {
            Json js;
            try {
                js = parseJsonStrict(strJson, "token");
            } catch (const std::exception &) {
                continue;
            }
            if (js.value("project_id", "") == strProjectId) {
                ossOut << js.value("project_id", "") << "\n";
            }
        }
        strOut = ossOut.str();
        state.close();
        return 0;
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return 1;
    }
}

void auditBootstrapOperation(const std::string &strRoot, int argc, char **argv, int nExitCode) {
    // 离线账号操作（创建、禁用、启用、授权、撤销、撤销会话）写本地审计日志。
    // 记录操作名、参数、操作者（OS 用户）与退出码；口令只经 stdin 传入，永不落盘。
    // 审计本身失败绝不阻断引导——它是留痕，不是准入控制。
    try {
        const auto nNowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
        Json jsLine = {{"audit", true},
                       {"op", argc >= 2 ? std::string(argv[1]) : std::string()},
                       {"exit_code", nExitCode},
                       {"ts_ms", nNowMs}};
        Json jsArgs = Json::array();
        std::string strPrevArg;
        for (int nIndex = 2; nIndex < argc; ++nIndex) {
            std::string strArg =
                argv[nIndex] == nullptr ? std::string() : std::string(argv[nIndex]);
            // 令牌明文绝不落盘：无论 --token <t> 还是 --token=<t> 形式都只保留占位。
            if (strPrevArg == "--token") {
                strArg = "[redacted]";
            } else if (strArg.starts_with("--token=")) {
                strArg = "--token=[redacted]";
            }
            jsArgs.push_back(strArg);
            strPrevArg = argv[nIndex] == nullptr ? std::string() : std::string(argv[nIndex]);
        }
        jsLine["args"] = jsArgs;
        const char *szOper = std::getenv("USER");
        if (szOper == nullptr) {
            szOper = std::getenv("LOGNAME");
        }
        jsLine["oper"] = szOper == nullptr ? std::string("unknown") : std::string(szOper);
        std::ofstream stream(std::filesystem::path(strRoot) / "bootstrap-audit.jsonl",
                             std::ios::app);
        if (!stream) {
            return;
        }
        stream << dumpJson(jsLine) << "\n";
    } catch (const std::exception &) {
        return;
    }
}

int bootstrapCreateUser(const std::string &strRoot, const std::string &strUsername,
                         const std::string &strPassword, const std::string &strDisplayName,
                         const std::vector<std::pair<std::string, bool>> &vProjects,
                         std::string &strUserId, std::string &strError,
                         const std::string &strOptUserId, std::string *pstrWarning, bool bAdmin,
                         std::vector<AdminQueueReceipt> *pvReceipts) {
    // 用户名规范校验必须在 C++ 侧统一执行。
    // 只有一处校验时，bootstrap 与 sp_admin 两条入口会漂移：曾出现 sp_admin 校验、
    // bootstrap 只查非空。
    std::string strPolicyError;
    if (!validateCreateUsername(strUsername, strPolicyError)) {
        strError = strPolicyError;
        return 1;
    }
    if (!validateCreatePassword(strPassword, strPolicyError)) {
        strError = strPolicyError;
        return 1;
    }
    if (vProjects.empty()) {
        strError = "必须指定至少一个项目";
        return 1;
    }
    if (!argon2Available()) {
        strError = "未编译 Argon2id 支持，无法创建账号（请安装 libargon2 后重建）";
        return 1;
    }
    strUserId = strOptUserId.empty() ? randomId() : strOptUserId;
    if (strUserId.size() != 32) {
        strError = "用户 ID 必须是 32 位十六进制";
        return 1;
    }
    const std::string strHash = passwordHash(strPassword);
    if (strHash.empty()) {
        strError = "密码哈希失败";
        return 1;
    }
    const std::string strNormalized = normalizeUsername(strUsername);
    // 建用户并携带管理员标志。口令明文绝不进入命令，只带 Argon2 哈希。
    if (enqueueAdminCommand(
            strRoot,
            cmd::encodeCreateWebUserAdmin(
                strUserId, asciiTrim(strUsername), strNormalized, strHash,
                strDisplayName.empty() ? asciiTrim(strUsername) : strDisplayName,
                bAdmin, bootstrapNowMs(), offlineEnvelope()),
            strError, pvReceipts) != 0) {
        return 1;
    }
    // 项目授权作为独立管理命令按序入队（apply 侧校验项目存在）。离线路径无法在入队时
    // 确认项目已应用——项目本身也在队列里，按序提交后必然先于授权生效。
    for (const auto &[strProjectId, bCanWrite] : vProjects) {
        if (enqueueAdminCommand(
                strRoot,
                cmd::encodeSetWebUserProjectAdmin(strUserId, strProjectId, bCanWrite,
                                                  offlineEnvelope()),
                strError, pvReceipts) != 0) {
            return 1;
        }
    }
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}

int bootstrapGrantUserProject(const std::string &strRoot, const std::string &strUserId,
                              const std::string &strProjectId, bool bCanWrite,
                              std::string &strError, std::string *pstrWarning,
                              std::vector<AdminQueueReceipt> *pvReceipts) {
    if (enqueueAdminCommand(
            strRoot,
            cmd::encodeSetWebUserProjectAdmin(strUserId, strProjectId, bCanWrite,
                                              offlineEnvelope()),
            strError, pvReceipts) != 0) {
        return 1;
    }
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}

int bootstrapRevokeUserProject(const std::string &strRoot, const std::string &strUserId,
                               const std::string &strProjectId, std::string &strError,
                               std::string *pstrWarning,
                               std::vector<AdminQueueReceipt> *pvReceipts) {
    // 裁决明确：撤销授权是删除 user/project/<user>/<project> 键（非置 can_write=false）。
    if (enqueueAdminCommand(strRoot,
                            cmd::encodeRevokeUserProject(strUserId, strProjectId,
                                                         offlineEnvelope()),
                            strError, pvReceipts) != 0) {
        return 1;
    }
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}

int bootstrapListProjects(const std::string &strRoot, std::string &strOut,
                          std::string &strError) {
    try {
        MetaState state(bootstrapConfig(strRoot), "bootstrap");
        state.open();
        std::ostringstream ossOut;
        // 新键空间：project/<len:pid> 下的每条都是项目记录。
        for (const std::string &strJson : state.listProjects()) {
            Json js;
            try {
                js = parseJsonStrict(strJson, "project");
            } catch (const std::exception &) {
                continue;
            }
            ossOut << js.value("project_id", "") << " " << js.value("project_name", "") << "\n";
        }
        // 过渡期：并入旧键扫描结果（尚未迁移的节点、或运行中安装旧快照后）。项目记录
        // 带 project_name；版本记录不带，据此区分（与迁移判定一致，另外排除含
        // package_id 的包记录）。迁移完成后此段恒为空。
        std::vector<std::string> vLegacyProjects;
        if (!state.listPackageMetaOnlyChecked(vLegacyProjects)) {
            throw std::runtime_error("包元数据枚举失败");
        }
        for (const std::string &strJson : vLegacyProjects) {
            Json js;
            try {
                js = parseJsonStrict(strJson, "package-meta");
            } catch (const std::exception &) {
                continue;
            }
            if (!MetaState::isProjectRecordJson(strJson)) {
                continue;
            }
            ossOut << js.value("project_id", "") << " " << js.value("project_name", "") << "\n";
        }
        strOut = ossOut.str();
        state.close();
        return 0;
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return 1;
    }
}

int bootstrapListTokensInfo(const std::string &strRoot, const std::string &strProjectId,
                            std::string &strOut, std::string &strError) {
    try {
        MetaState state(bootstrapConfig(strRoot), "bootstrap");
        state.open();
        std::ostringstream ossOut;
        for (const auto &entry :
             state.scanGenericWithKeys(MetaState::cfMeta(), std::string(kPrefixToken))) {
            Json js;
            try {
                js = parseJsonStrict(entry.m_strValue, "token");
            } catch (const std::exception &) {
                continue;
            }
            if (js.value("project_id", "") != strProjectId) {
                continue;
            }
            const bool bRevoked = js.contains("revoked_at") && !js["revoked_at"].is_null();
            ossOut << digestFromTokenKey(entry.m_strKey) << " "
                   << (js.value("can_write", 0) != 0 ? "write" : "read") << " "
                   << (bRevoked ? "revoked" : "active") << "\n";
        }
        strOut = ossOut.str();
        state.close();
        return 0;
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return 1;
    }
}

int bootstrapRevokeToken(const std::string &strRoot, const std::string &strDigest,
                         std::string &strError, std::string *pstrWarning,
                         std::vector<AdminQueueReceipt> *pvReceipts) {
    // 幂等：记录不存在也算成功，由 apply 内判定。
    if (enqueueAdminCommand(strRoot, cmd::encodeRevokeToken(strDigest, offlineEnvelope()),
                            strError, pvReceipts) != 0) {
        return 1;
    }
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}

int bootstrapRevokeAllTokens(const std::string &strRoot, const std::string &strProjectId,
                             std::string &strOut, std::string &strError,
                             std::string *pstrWarning,
                             std::vector<AdminQueueReceipt> *pvReceipts) {
    // 项目级撤销水位用一条有界命令，不扫描也不重写无界令牌集。
    // strOut 报告的是“已受理的全量吊销”语义，具体失效由启动后 apply 的撤销水位承担。
    if (enqueueAdminCommand(strRoot,
                            cmd::encodeRevokeAllTokens(strProjectId, offlineEnvelope()),
                            strError, pvReceipts) != 0) {
        return 1;
    }
    strOut = "all";
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}

int bootstrapListUsers(const std::string &strRoot, std::string &strOut, std::string &strError) {
    try {
        MetaState state(bootstrapConfig(strRoot), "bootstrap");
        state.open();
        std::ostringstream ossOut;
        // user/name/<normalized> 每用户一条，避免与 user/id/、user/project/ 重叠。
        const std::string strPrefix = std::string(kPrefixUser) + "name/";
        for (const std::string &strJson : state.scanGeneric(MetaState::cfMeta(), strPrefix)) {
            const auto optUser = decodeWebUser(strJson);
            if (!optUser.has_value()) {
                continue;
            }
            ossOut << optUser->m_strUserId << " " << optUser->m_strUsername << " "
                   << (optUser->m_bDisabled ? "disabled" : "active") << "\n";
        }
        strOut = ossOut.str();
        state.close();
        return 0;
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return 1;
    }
}

int bootstrapSetUserDisabled(const std::string &strRoot, const std::string &strUserId,
                             bool bDisable, std::string &strError, std::string *pstrWarning,
                             std::vector<AdminQueueReceipt> *pvReceipts) {
    // 禁用时在同一批内推进该用户的会话撤销水位，apply 内完成，既有会话立即失效。
    if (enqueueAdminCommand(strRoot,
                            cmd::encodeSetWebUserDisabled(strUserId, bDisable, offlineEnvelope()),
                            strError, pvReceipts) != 0) {
        return 1;
    }
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}

int bootstrapFeatureStatus(const std::string &strRoot, std::string &strOut,
                           std::string &strError) {
    try {
        MetaState state(bootstrapConfig(strRoot), "bootstrap");
        state.open();
        std::ostringstream ossOut;
        // 只读本节点已应用的标记：键缺失 = 未启用（保守方向，与状态机判定一致）。
        ossOut << "safe_blob_gc_enabled: " << (state.safeBlobGcEnabled() ? "true" : "false")
               << "\n";
        ossOut << "chunkref_index_enabled: " << (state.chunkRefIndexEnabled() ? "true" : "false")
               << "\n";
        ossOut << "chunkref_index_backfill_complete: "
               << (state.chunkRefIndexBackfillComplete() ? "true" : "false") << "\n";
        ossOut << "conversion_cancel_resolution_enabled: "
               << (state.conversionCancelResolutionEnabled() ? "true" : "false") << "\n";
        ossOut << "resumable_upload_assembly_enabled: "
               << (state.resumableUploadAssemblyEnabled() ? "true" : "false") << "\n";
        // credential_order_v1 是撤销顺序语义的复制边界，与在线查询用同一个解码入口。
        ossOut << "credential_order_v1_enabled: "
               << (state.credentialOrderEnabled() ? "true" : "false") << "\n";
        strOut = ossOut.str();
        state.close();
        return 0;
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return 1;
    }
}

int bootstrapDisposeChunkGcTombstone(const std::string &strRoot,
                                     const std::string &strChunkId,
                                     const std::string &strAction,
                                     const std::string &strReason, std::string &strOut,
                                     std::string &strError, std::string *pstrWarning,
                                     std::vector<AdminQueueReceipt> *pvReceipts) {
    // 输入形状与 apply 侧同口径：坏输入在这里就拒绝，别把"人工确认"变成一次猜。
    if (!isHexSha256(strChunkId)) {
        strError = "chunk_id 必须是 64 位十六进制";
        return 1;
    }
    if (strAction != "delete" && strAction != "quarantine") {
        strError = "action 必须是 delete 或 quarantine";
        return 1;
    }
    if (strReason.empty() || strReason.size() > 256) {
        strError = "reason 必填且不超过 256 字节（处置记录要能回答「为什么」）";
        return 1;
    }
    // 只读打开取现场墓碑原文：完整值 CAS 的预期值在这一刻钉住，命令真正 apply 时若墓碑
    // 已变化（被别的流程处理）会逐项跳过，不会按旧确认删掉别的东西。
    std::string strTombstone;
    try {
        MetaState state(bootstrapConfig(strRoot), "bootstrap");
        state.openReadOnly();  // 离线入口只读状态机：写入只经 Raft apply 生效
        if (!state.chunkGcV2Enabled()) {
            state.close();
            strError = "chunk_gc_v2 未启用：启用前旧 purge 仍认领墓碑，不接受人工处置";
            return 1;
        }
        const auto optTombstone = state.getChunkGc(strChunkId);
        if (!optTombstone.has_value()) {
            state.close();
            strError = "墓碑不存在（可能已被回填/处置处理）";
            return 1;
        }
        strTombstone = *optTombstone;
        state.close();
    } catch (const std::exception &errorException) {
        strError = std::string("读取墓碑失败（确认服务已停止、数据目录可读）: ") +
                   errorException.what();
        return 1;
    }
    const std::string strCommand = cmd::encodeDisposeChunkGcTombstone(
        {{strChunkId, strTombstone, strAction, strReason}}, bootstrapNowMs());
    if (enqueueAdminCommand(strRoot, strCommand, strError, pvReceipts) != 0) {
        return 1;
    }
    strOut = strChunkId;
    if (pstrWarning != nullptr) {
        *pstrWarning =
            "墓碑处置命令已入队，将在节点启动后经 Raft 提交（cv=3 门控）对全集群生效；"
            "入队成功不等于已处置。处置只写只读记录并删除墓碑，不动任何块文件。";
    }
    return 0;
}

int bootstrapEnableSafeBlobGc(const std::string &strRoot, std::string &strOut,
                              std::string &strError, std::string *pstrWarning,
                              std::vector<AdminQueueReceipt> *pvReceipts) {
    // 离线入队（与其它改状态引导一致）：命令带写死的 admin_op_id 与 offline_queue 来源，
    // 节点启动后由队列消费器经 Raft 提交——因此同样走 cv=3 门控与 adminop/ 去重、审计。
    const cmd::AdminEnvelope env = offlineEnvelope();
    if (enqueueAdminCommand(strRoot, cmd::encodeAdminEnableSafeBlobGc(env), strError,
                            pvReceipts) != 0) {
        return 1;
    }
    strOut = env.m_strAdminOpId;
    if (pstrWarning != nullptr) {
        *pstrWarning = "功能标记启用命令已入队，将在节点启动后经 Raft 提交（cv=3 多数派门控）"
                       "对全集群生效；入队成功不等于已生效。";
    }
    return 0;
}

int bootstrapEnableChunkRefIndex(const std::string &strRoot, std::string &strOut,
                                 std::string &strError, std::string *pstrWarning,
                                 std::vector<AdminQueueReceipt> *pvReceipts) {
    const cmd::AdminEnvelope env = offlineEnvelope();
    if (enqueueAdminCommand(strRoot, cmd::encodeAdminEnableChunkRefIndex(env), strError,
                            pvReceipts) != 0) {
        return 1;
    }
    strOut = env.m_strAdminOpId;
    if (pstrWarning != nullptr) {
        *pstrWarning = "功能标记启用命令已入队，将在节点启动后经 Raft 提交（cv=2 多数派门控）"
                       "对全集群生效；索引回填由节点上的审计任务随后推进。";
    }
    return 0;
}

int bootstrapEnableConversionCancelResolution(const std::string &strRoot, std::string &strOut,
                                              std::string &strError, std::string *pstrWarning,
                                              std::vector<AdminQueueReceipt> *pvReceipts) {
    // 离线入队（与其它改状态引导一致）：命令带写死的 admin_op_id 与 offline_queue 来源，
    // 节点启动后由队列消费器经 Raft 提交——因此同样走 cv=3 门控与 adminop/ 去重、审计。
    const cmd::AdminEnvelope env = offlineEnvelope();
    if (enqueueAdminCommand(strRoot, cmd::encodeAdminEnableConversionCancelResolution(env),
                            strError, pvReceipts) != 0) {
        return 1;
    }
    strOut = env.m_strAdminOpId;
    if (pstrWarning != nullptr) {
        *pstrWarning = "功能标记启用命令已入队，将在节点启动后经 Raft 提交（cv=3 多数派门控）"
                       "对全集群生效；入队成功不等于已生效。";
    }
    return 0;
}

int bootstrapEnableResumableUploadAssembly(const std::string &strRoot, std::string &strOut,
                                             std::string &strError, std::string *pstrWarning,
                                             std::vector<AdminQueueReceipt> *pvReceipts) {
    // resumable_upload_assembly 是装配所有权语义的复制边界。
    // 与其他改状态引导一致走离线入队：命令带写死的 admin_op_id 与 offline_queue 来源，
    // 节点启动后由队列消费器经 Raft 提交，因此同样受 cv=3 门控（全集群支持才可能提交成功）
    // 与 adminop/ 去重、审计约束。
    const cmd::AdminEnvelope env = offlineEnvelope();
    if (enqueueAdminCommand(strRoot, cmd::encodeAdminEnableResumableUploadAssembly(env),
                            strError, pvReceipts) != 0) {
        return 1;
    }
    strOut = env.m_strAdminOpId;
    if (pstrWarning != nullptr) {
        *pstrWarning = "功能标记启用命令已入队，将在节点启动后经 Raft 提交（cv=3 多数派门控）"
                       "对全集群生效；入队成功不等于已生效。";
    }
    return 0;
}

int bootstrapEnableCredentialOrderV1(const std::string &strRoot, std::string &strOut,
                                     std::string &strError, std::string *pstrWarning,
                                     std::vector<AdminQueueReceipt> *pvReceipts) {
    // credential_order_v1 是撤销按 Raft 顺序裁决的复制边界。
    // 与其他改状态引导一致走离线入队：命令带写死的 admin_op_id 与 offline_queue 来源，
    // 节点启动后由队列消费器经 Raft 提交，因此同样受 cv=3 门控（全集群支持才可能提交成功）
    // 与 adminop/ 去重、审计约束。
    const cmd::AdminEnvelope env = offlineEnvelope();
    if (enqueueAdminCommand(strRoot, cmd::encodeAdminEnableCredentialOrderV1(env), strError,
                            pvReceipts) != 0) {
        return 1;
    }
    strOut = env.m_strAdminOpId;
    if (pstrWarning != nullptr) {
        *pstrWarning = "功能标记启用命令已入队，将在节点启动后经 Raft 提交（cv=3 多数派门控）"
                       "对全集群生效；入队成功不等于已生效。";
    }
    return 0;
}

namespace {

// 校验一份成员集合与 learner 集合：非空、无空项、无重复、互不重叠。
//
// - 供 `bootstrapClusterMembership` 与新加的替换入队共用；两条命令都要求同一份形状。
// - 只做就地校验并给出精确错误，不改动调用方的顺序（Raft 成员比较按集合语义）。
int validateClusterMemberSets(const std::vector<std::string> &vVoters,
                              const std::vector<std::string> &vLearners,
                              std::string &strError) {
    if (vVoters.empty()) {
        strError = "voters 不能为空";
        return 2;
    }
    std::set<std::string> setVoters;
    for (const std::string &strNode : vVoters) {
        if (strNode.empty() || !setVoters.insert(strNode).second) {
            strError = "voters 含空项或重复项";
            return 2;
        }
    }
    std::set<std::string> setLearners;
    for (const std::string &strNode : vLearners) {
        if (strNode.empty()) {
            strError = "learners 含空项";
            return 2;
        }
        if (setVoters.count(strNode) != 0) {
            strError = "learners 与 voters 重叠: " + strNode;
            return 2;
        }
        if (!setLearners.insert(strNode).second) {
            strError = "learners 含重复项: " + strNode;
            return 2;
        }
    }
    return 0;
}

// 把节点列表转成 JSON 数组（保持入参顺序）。
Json nodeArray(const std::vector<std::string> &vNodes) {
    Json jsNodes = Json::array();
    for (const std::string &strNode : vNodes) {
        jsNodes.push_back(strNode);
    }
    return jsNodes;
}

}  // namespace

int bootstrapClusterMembership(const std::string &strRoot,
                               const std::vector<std::string> &vVoters,
                               const std::vector<std::string> &vLearners, std::string &strOut,
                               std::string &strError, std::string *pstrWarning,
                               std::vector<AdminQueueReceipt> *pvReceipts) {
    if (const int nInvalid = validateClusterMemberSets(vVoters, vLearners, strError);
        nInvalid != 0) {
        return nInvalid;
    }
    const std::string strAdminOpId = randomId();
    Json jsCommand = {{"op", "cluster_change_membership"},
                      {"voters", nodeArray(vVoters)},
                      {"learners", nodeArray(vLearners)},
                      {"admin_op_id", strAdminOpId}};
    try {
        RaftLog raftLog(bootstrapConfig(strRoot), "bootstrap");
        raftLog.open();
        const RaftConfState conf = raftLog.confState();
        raftLog.close();
        if (conf.m_bSeeded && conf.m_u64ConfIndex == conf.m_u64CommittedIndex) {
            jsCommand["expected_conf_index"] = conf.m_u64CommittedIndex;
        }
    } catch (const std::exception &) {
        // 入队路径随后会打开同一目录并报告具体错误；未初始化场景省略期望配置索引。
    }
    const std::string strCommand = dumpJson(jsCommand);
    if (enqueueAdminCommand(strRoot, strCommand, strError, pvReceipts) != 0) {
        return 1;
    }
    strOut = strAdminOpId;
    if (pstrWarning != nullptr) {
        *pstrWarning =
            "成员变更命令已入队，将在节点启动后由 Leader 经 Raft 提交；入队成功不等于已生效。"
            "成员变更只改投票集/ learner 集，不改 Placement 副本集与容量。";
    }
    return 0;
}

int bootstrapClusterPromoteReplacement(const std::string &strRoot,
                                       const std::string &strRetired,
                                       const std::string &strTarget,
                                       uint64_t u64ExpectedConfIndex,
                                       const std::vector<std::string> &vVoters,
                                       const std::vector<std::string> &vLearners,
                                       std::string &strOut, std::string &strError,
                                       std::string *pstrWarning,
                                       std::vector<AdminQueueReceipt> *pvReceipts) {
    // 1) 目标集合本身的形状（与通用成员变更同一口径）。
    if (const int nInvalid = validateClusterMemberSets(vVoters, vLearners, strError);
        nInvalid != 0) {
        return nInvalid;
    }
    // 2) 两个角色 ID：非空且互不相同。
    if (strRetired.empty() || strTarget.empty()) {
        strError = "--retired 与 --target 都必须非空";
        return 2;
    }
    if (strRetired == strTarget) {
        strError = "--retired 与 --target 必须不同";
        return 2;
    }
    // 3) target 必须在目标 voters 内、且不能同时是 learner。
    const auto iterTargetVoter =
        std::find(vVoters.begin(), vVoters.end(), strTarget);
    if (iterTargetVoter == vVoters.end()) {
        strError = "--target 必须出现在目标 --voters 内: " + strTarget;
        return 2;
    }
    if (std::find(vLearners.begin(), vLearners.end(), strTarget) != vLearners.end()) {
        strError = "--target 不能同时出现在目标 --learners 内: " + strTarget;
        return 2;
    }
    // 4) retired 必须已不在任何目标集合内（替换完成后它不再是成员）。
    if (std::find(vVoters.begin(), vVoters.end(), strRetired) != vVoters.end() ||
        std::find(vLearners.begin(), vLearners.end(), strRetired) != vLearners.end()) {
        strError = "--retired 不能出现在目标 --voters/--learners 内: " + strRetired;
        return 2;
    }
    // 5) 专用 op：旧消费者不认识它，必须显式拒绝而不是当普通 promote 执行。
    const std::string strAdminOpId = randomId();
    const Json jsReplacement = {{"retired", strRetired},
                                {"target", strTarget},
                                {"expected_conf_index", u64ExpectedConfIndex}};
    const std::string strCommand = dumpJson({{"op", "cluster_promote_replacement"},
                                             {"voters", nodeArray(vVoters)},
                                             {"learners", nodeArray(vLearners)},
                                             {"admin_op_id", strAdminOpId},
                                             {"replacement", jsReplacement}});
    if (enqueueAdminCommand(strRoot, strCommand, strError, pvReceipts) != 0) {
        return 1;
    }
    strOut = strAdminOpId;
    if (pstrWarning != nullptr) {
        *pstrWarning =
            "替换式成员变更已入队（cluster_promote_replacement），将在节点启动后由 Leader 经 "
            "Raft 提交；入队成功不等于已生效。该 op 只有新二进制认识：混跑或回退到旧二进制时"
            "旧队列消费者可能对未知 op fail-stop，部署前必须先停服务再入队。";
    }
    return 0;
}


int bootstrapRevokeUserSessions(const std::string &strRoot, const std::string &strUserId,
                                std::string &strOut, std::string &strError,
                                std::string *pstrWarning,
                                std::vector<AdminQueueReceipt> *pvReceipts) {
    // 用一条命令原子失效（会话撤销水位），不扫描无界会话集。
    if (enqueueAdminCommand(strRoot,
                            cmd::encodeRevokeUserSessions(strUserId, offlineEnvelope()),
                            strError, pvReceipts) != 0) {
        return 1;
    }
    strOut = "all";
    if (pstrWarning != nullptr) {
        *pstrWarning = "管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效。";
    }
    return 0;
}


// ---- 同一停机窗口内的依赖：pending 创建目标 ----
namespace {

// 队列扫描上限：队列正常只有个位数条目；触顶说明队列异常堆积，宁可失败也不返回半份清单。
constexpr int kAdminQueueScanLimit = 10000;

// 管理队列里尚未提交的创建目标。只提取依赖解析需要的字段（ID / 规范化名称 / 序号），
// 不把命令载荷交给调用方——查询输出因此天然不含凭据与业务正文。
struct PendingTarget {
    uint64_t m_u64Seq = 0;
    std::string m_strKind;  // "project" | "user"
    std::string m_strId;
    std::string m_strName;
    std::string m_strNameNormalized;  // 用户名规范化键（项目为空）
};

// 扫描本地队列的创建命令，按 seq 升序。
//
// - 条目不可解析、缺 op 或缺目标 ID：损坏队列，不猜。
// - 同一目标出现两次：重复创建，不任意挑一个。
// - 条目标记 blocked（失败确认，本仓库尚未落盘该族，按前向兼容处理）：更早的失败会让
// 后续依赖命令永不生效，必须先处置。
// - 返回 false 时 strError 已填。
bool collectPendingTargets(const std::string &strRoot, std::vector<PendingTarget> &vOut,
                           std::string &strError) {
    std::vector<std::pair<uint64_t, std::string>> vEntries;
    try {
        RaftLog raftLog(bootstrapConfig(strRoot), "bootstrap");
        raftLog.open();
        vEntries = raftLog.listAdminQueueEntries(kAdminQueueScanLimit);
        raftLog.close();
    } catch (const std::exception &errorException) {
        strError = std::string("读取管理队列失败（请确认服务已停止）: ") + errorException.what();
        return false;
    }
    if (static_cast<int>(vEntries.size()) >= kAdminQueueScanLimit) {
        strError = "管理队列条目过多，无法安全解析待创建目标；请先处置队列";
        return false;
    }
    std::set<std::string> setProjectIds;
    std::set<std::string> setUserNames;
    for (const auto &[u64Seq, strPayload] : vEntries) {
        Json jsCommand;
        try {
            jsCommand = parseJsonStrict(strPayload, "admin queue entry");
        } catch (const std::exception &) {
            strError = "管理队列条目损坏（seq=" + std::to_string(u64Seq) +
                       "），拒绝推断待创建目标；请先处置队列";
            return false;
        }
        if (!jsCommand.is_object()) {
            strError = "管理队列条目损坏（seq=" + std::to_string(u64Seq) +
                       "），拒绝推断待创建目标；请先处置队列";
            return false;
        }
        if (jsCommand.value("blocked", false)) {
            strError = "管理队列中存在更早的失败（blocked）条目（seq=" + std::to_string(u64Seq) +
                       "），其后的创建命令不会生效；请先按队列诊断处置";
            return false;
        }
        const std::string strOp = jsCommand.value("op", std::string());
        PendingTarget target;
        target.m_u64Seq = u64Seq;
        if (strOp == cmd::kCreateProject) {
            target.m_strKind = "project";
            target.m_strId = jsCommand.value("project_id", std::string());
            target.m_strName = jsCommand.value("project_name", std::string());
            if (target.m_strId.empty()) {
                strError = "管理队列条目缺少项目 ID（seq=" + std::to_string(u64Seq) + "）";
                return false;
            }
            if (!setProjectIds.insert(target.m_strId).second) {
                strError = "管理队列中存在重复的待创建项目：" + target.m_strId +
                           "（依赖目标不唯一，拒绝推断）";
                return false;
            }
        } else if (strOp == cmd::kAdminCreateWebUser) {
            target.m_strKind = "user";
            target.m_strId = jsCommand.value("user_id", std::string());
            target.m_strName = jsCommand.value("username", std::string());
            target.m_strNameNormalized = jsCommand.value("username_normalized", std::string());
            if (target.m_strId.empty() || target.m_strNameNormalized.empty()) {
                strError = "管理队列条目缺少用户 ID 或规范化用户名（seq=" +
                           std::to_string(u64Seq) + "）";
                return false;
            }
            if (!setUserNames.insert(target.m_strNameNormalized).second) {
                strError = "管理队列中存在同名的待创建用户：" + target.m_strNameNormalized +
                           "（依赖目标不唯一，拒绝推断）";
                return false;
            }
        } else {
            // 非创建命令不构成依赖候选（吊销/禁用等按序生效，不改变"可引用哪个目标"）。
            continue;
        }
        vOut.push_back(std::move(target));
    }
    return true;
}

// 已应用项目记录（新键 project/<id> 优先，过渡期并入旧键里的项目记录）。
void appendAppliedProject(Json &jsOut, std::set<std::string> &setIds,
                          const std::string &strProjectId, const std::string &strName) {
    if (strProjectId.empty() || !setIds.insert(strProjectId).second) {
        return;
    }
    jsOut.push_back(
        {{"project_id", strProjectId}, {"name", strName}, {"state", "applied"}, {"queue_seq", nullptr}});
}

}  // namespace

int bootstrapListProjectsJson(const std::string &strRoot, bool bIncludePending,
                              std::string &strOut, std::string &strError) {
    std::vector<PendingTarget> vPending;
    if (bIncludePending && !collectPendingTargets(strRoot, vPending, strError)) {
        return 1;
    }
    try {
        MetaState state(bootstrapConfig(strRoot), "bootstrap");
        state.open();
        Json jsProjects = Json::array();
        std::set<std::string> setAppliedIds;
        for (const std::string &strJson : state.listProjects()) {
            Json js;
            try {
                js = parseJsonStrict(strJson, "project");
            } catch (const std::exception &) {
                continue;
            }
            appendAppliedProject(jsProjects, setAppliedIds, js.value("project_id", std::string()),
                                 js.value("project_name", std::string()));
        }
        std::vector<std::string> vLegacyProjects;
        if (!state.listPackageMetaOnlyChecked(vLegacyProjects)) {
            throw std::runtime_error("包元数据枚举失败");
        }
        for (const std::string &strJson : vLegacyProjects) {
            if (!MetaState::isProjectRecordJson(strJson)) {
                continue;
            }
            Json js;
            try {
                js = parseJsonStrict(strJson, "package-meta");
            } catch (const std::exception &) {
                continue;
            }
            appendAppliedProject(jsProjects, setAppliedIds, js.value("project_id", std::string()),
                                 js.value("project_name", std::string()));
        }
        state.close();
        // pending 按序追加：已应用目标在前，队列中更早的创建目标随后（seq 升序）。
        for (const PendingTarget &target : vPending) {
            if (target.m_strKind != "project" || setAppliedIds.count(target.m_strId) != 0) {
                continue;  // 已应用的目标不再是 pending（同一 ID 已在上面输出）
            }
            jsProjects.push_back({{"project_id", target.m_strId},
                                  {"name", target.m_strName},
                                  {"state", "pending"},
                                  {"queue_seq", target.m_u64Seq}});
        }
        strOut = dumpJson({{"projects", jsProjects}});
        return 0;
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return 1;
    }
}

int bootstrapListUsersJson(const std::string &strRoot, bool bIncludePending, std::string &strOut,
                           std::string &strError) {
    std::vector<PendingTarget> vPending;
    if (bIncludePending && !collectPendingTargets(strRoot, vPending, strError)) {
        return 1;
    }
    try {
        MetaState state(bootstrapConfig(strRoot), "bootstrap");
        state.open();
        Json jsUsers = Json::array();
        std::set<std::string> setNames;
        const std::string strPrefix = std::string(kPrefixUser) + "name/";
        for (const std::string &strJson : state.scanGeneric(MetaState::cfMeta(), strPrefix)) {
            const auto optUser = decodeWebUser(strJson);
            if (!optUser.has_value()) {
                continue;
            }
            if (!setNames.insert(optUser->m_strUsernameNormalized).second) {
                // 已应用记录重名：状态机本应保证唯一，出现即数据异常——不猜哪一个。
                strError = "已应用用户记录出现同名（规范化名 " + optUser->m_strUsernameNormalized +
                           "），拒绝推断依赖目标";
                state.close();
                return 1;
            }
            jsUsers.push_back({{"user_id", optUser->m_strUserId},
                               {"username", optUser->m_strUsername},
                               {"name_normalized", optUser->m_strUsernameNormalized},
                               {"state", optUser->m_bDisabled ? "disabled" : "applied"},
                               {"queue_seq", nullptr}});
        }
        state.close();
        // pending 用户按序追加；与已应用同名 = 该创建命令必然被 apply 判 username_exists，
        // 依赖解析必须明确失败，而不是挑一个（更不许把 pending 混进"当前有效用户"）。
        for (const PendingTarget &target : vPending) {
            if (target.m_strKind != "user") {
                continue;
            }
            if (setNames.count(target.m_strNameNormalized) != 0) {
                strError = "待创建用户与已存在用户同名：" + target.m_strNameNormalized +
                           "（队列 seq=" + std::to_string(target.m_u64Seq) +
                           " 的创建命令不会生效；请先处置）";
                return 1;
            }
            setNames.insert(target.m_strNameNormalized);
            jsUsers.push_back({{"user_id", target.m_strId},
                               {"username", target.m_strName},
                               {"name_normalized", target.m_strNameNormalized},
                               {"state", "pending"},
                               {"queue_seq", target.m_u64Seq}});
        }
        strOut = dumpJson({{"users", jsUsers}});
        return 0;
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return 1;
    }
}

}  // namespace engine
}  // namespace sp
