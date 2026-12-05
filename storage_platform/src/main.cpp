/**
 * @file main.cpp
 * @brief 服务进程入口，以及离线引导与运维子命令。
 *
 * 约束：
 *   - 引导与离线运维子命令在读取运行配置之前处理，不依赖监听端口与 TLS。
 *   - 多数子命令要求服务已停止：它们取 STORAGE_ROOT 的同一把实例锁，拿不到即退出。
 *   - 令牌与密码只从 stdin 或环境变量读取，不接受命令行参数。
 *   - 退出码：0 成功；1 执行失败；2 用法错误、未取得实例锁，或只读检测查出异常。
 */

#include <signal.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <termios.h>
#include <unistd.h>

#include "api/service.h"
#include "common/config.h"
#include "common/periodic_tasks.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/pathcheck.h"
#include "engine/adminqueue.h"
#include "engine/bootstrap.h"
#include "engine/inspect.h"
#include "engine/manifestaudit.h"
#include "engine/metastate.h"
#include "engine/raftlog.h"
#include "engine/rebuildsnapshot.h"
#include "engine/repairsnapshot.h"
#include "common/log.h"
#include "http/server.h"

#ifndef SP_SERVER_VERSION
#define SP_SERVER_VERSION "0.1.0"
#endif

namespace {

constexpr const char *kServerVersion = SP_SERVER_VERSION;

std::atomic<bool> g_bStopping{false};
// 信号自管道：handler 只做 signal-safe 的写；常规线程阻塞读它并调用 stop()。
// stop() 会加锁、join 与 sleep，绝不能在信号上下文执行。
int g_arrSignalFd[2] = {-1, -1};

// 信号处理：置停止标志并向自管道写一字节，其余工作交给停止线程。
void handleSignal(int /*nSignal*/) {
    g_bStopping.store(true);
    if (g_arrSignalFd[1] >= 0) {
        const char cByte = 1;
        // async-signal-safe：write 是安全的。管道满（EAGAIN）时忽略，
        // 读侧仍会因 g_bStopping 被轮询到。
        const ssize_t nIgnored = ::write(g_arrSignalFd[1], &cByte, 1);
        (void)nIgnored;
    }
}

// 从 TTY 隐藏回显读取一行密码（§7）。
//
// - 非 TTY（管道、CI secret）按一行普通读取，便于脚本化引导。
// - tcgetattr 或 tcsetattr 失败时退回普通读取，不阻断引导。
std::string readPasswordLine() {
    std::string strLine;
    if (isatty(STDIN_FILENO) == 0) {
        std::getline(std::cin, strLine);
        return strLine;
    }
    termios stOld {};
    if (tcgetattr(STDIN_FILENO, &stOld) != 0) {
        std::getline(std::cin, strLine);
        return strLine;
    }
    termios stNew = stOld;
    stNew.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &stNew) != 0) {
        std::getline(std::cin, strLine);
        return strLine;
    }
    std::fprintf(stderr, "密码: ");
    std::getline(std::cin, strLine);
    std::fputc('\n', stderr);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &stOld);
    return strLine;
}

}  // namespace

// 引导子命令族：bootstrap-<project|token|list-tokens|list-projects|revoke-token|
// revoke-all-tokens|user|list-users|disable-user|enable-user|revoke-user-sessions|
// grant-project|revoke-project|feature-status|enable-safe-blob-gc|enable-chunkref-index>。
//
// - 写入引擎本地状态机，属离线操作，服务必须停止。
// - 参数经 argv 传入，令牌与密码因此不会进 shell 历史。
//
// 同一入口还承载离线运维子命令。服务运行期间持有数据目录的实例锁与 RocksDB LOCK，
// 同目录再开会被拒绝，因此都必须先停止服务：
// - inspect-state：只读检测，不写任何文件。
// - migrate-state：项目记录键空间迁移，不可降级。
// - rebuild-snapshot：从完好的 MetaState 重新导出快照（情况 A/B）。
// - repair-snapshot：从已损坏的快照文本重建四个数值键族的键（情况 D，最后手段）；
//   默认 dry-run，--apply 才写回。
// - audit-manifests：清单路径存量审计，只统计非法单路径、重复与前缀冲突的数量，
//   报告脱敏，不做任何修复。
// - inspect-admin-queue：只读列出 admin_queue/<seq> 的状态、原因码与时间，脱敏、
//   可过滤、支持 --json；运行中取不到锁即退出码 2。
// - ack-admin-queue-failure --seq <N> [--admin-op-id <id>]：确认处置 blocked/failed
//   条目（归档、移除条目与移除诊断在同一批次），幂等；pending 与 applied 拒绝；
//   不自动重试，也不丢弃业务命令。
//
// 用法示例：
//   storage-server rebuild-snapshot
//   storage-server repair-snapshot [--apply]
//   storage-server audit-manifests

namespace {

struct BootstrapContext {
    int m_nArgc;
    char **m_pArgv;
    const std::string &m_strRoot;
    std::string &m_strError;
    std::string &m_strWarning;
    bool m_bJson;
    bool m_bIncludePending;

    // 非 JSON 模式把暂存告警打到 stderr 并清空；JSON 模式由回执的 warning 字段携带。
    void flushWarning() {
        if (!m_bJson && !m_strWarning.empty()) {
            std::fprintf(stderr, "%s\n", m_strWarning.c_str());
            m_strWarning.clear();
        }
    }
    // 输出入队回执：业务字段加 status=QUEUED 与 commands 列表，stdout 只有一行。
    void printQueuedJson(
        const sp::Json &jsFields,
        const std::vector<sp::engine::AdminQueueReceipt> &vReceipts) const {
        sp::Json jsCommands = sp::Json::array();
        for (const sp::engine::AdminQueueReceipt &receipt : vReceipts) {
            jsCommands.push_back({{"admin_op_id", receipt.m_strAdminOpId},
                                  {"queue_seq", receipt.m_u64Seq},
                                  {"action", receipt.m_strAction}});
        }
        sp::Json jsOut = jsFields;
        jsOut["status"] = "QUEUED";
        jsOut["commands"] = jsCommands;
        jsOut["command_count"] = jsCommands.size();
        if (!vReceipts.empty()) {
            jsOut["admin_op_id"] = vReceipts.front().m_strAdminOpId;
            jsOut["queue_seq"] = vReceipts.front().m_u64Seq;
        }
        if (!m_strWarning.empty()) {
            jsOut["warning"] = m_strWarning;
        }
        std::printf("%s\n", sp::dumpJson(jsOut).c_str());
    }
    // 取 --flag 之后紧跟的取值；未出现时返回空串。
    std::string argValue(const std::string &strFlag) const {
        for (int nIndex = 2; nIndex + 1 < m_nArgc; ++nIndex) {
            if (strFlag == m_pArgv[nIndex]) {
                return m_pArgv[nIndex + 1];
            }
        }
        return std::string();
    }
};

// 创建项目并输出 project_id；--json 时输出入队回执。
static int bootstrapProject(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc < 3) {
        std::fprintf(stderr, "用法: bootstrap-project <name> [--id <32hex>]\n");
        return 2;
    }
    std::string strProjectId;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapCreateProject(strRoot, argv[2], strProjectId, strError,
                                           argValue("--id"), &strWarning,
                                           bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "创建项目失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", "bootstrap-project"},
                         {"targets", {{"project_id", strProjectId}, {"name", argv[2]}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("project_id: %s\nname: %s\n", strProjectId.c_str(), argv[2]);
    return 0;
}

// 为一个项目签发令牌；明文只在 stdout 出现一次。
static int bootstrapToken(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc < 3) {
        std::fprintf(stderr,
                     "用法: bootstrap-token <project_id> [--write] [--token-stdin]\n"
                     "  显式令牌请用环境变量 SP_BOOTSTRAP_TOKEN 或 --token-stdin 从 stdin 读一行。\n");
        return 2;
    }
    // --token 已废弃：明文会进 shell history、/proc/<pid>/cmdline 与审计日志。
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        const std::string strArg =
            argv[nIndex] == nullptr ? std::string() : std::string(argv[nIndex]);
        if (strArg == "--token" || strArg.starts_with("--token=")) {
            std::fprintf(stderr,
                         "错误：--token 参数已废弃（明文令牌会泄入 shell history、"
                         "/proc/<pid>/cmdline 与审计日志）。\n"
                         "请通过 stdin 传入：echo <token> | storage-server bootstrap-token "
                         "<project_id> --token-stdin\n"
                         "或设置环境变量 SP_BOOTSTRAP_TOKEN。\n");
            return 2;
        }
    }
    bool bWrite = false;
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        if (std::string(argv[nIndex]) == "--write") {
            bWrite = true;
        }
    }
    // 非命令行输入通道（store-design §2.1）：环境变量优先，其次 --token-stdin 读一行；
    // 两者都没有时由引擎生成随机令牌。
    std::string strExplicit;
    if (const char *szEnvToken = std::getenv("SP_BOOTSTRAP_TOKEN")) {
        strExplicit = szEnvToken;
    } else {
        bool bFromStdin = false;
        for (int nIndex = 2; nIndex < argc; ++nIndex) {
            if (std::string(argv[nIndex]) == "--token-stdin") {
                bFromStdin = true;
            }
        }
        if (bFromStdin) {
            std::string strLine;
            if (!std::getline(std::cin, strLine)) {
                std::fprintf(stderr, "未能从 stdin 读取令牌\n");
                return 2;
            }
            // 令牌契约为 64 位小写十六进制；Windows/CRLF 管道会在行尾留下 '\r'，
            // 保留它只会以"格式不合法"这种不直观的方式失败。这里只去掉行尾的
            // CR/LF，不 trim 其它字符（也不接受地址两端的空白）。
            while (!strLine.empty() &&
                   (strLine.back() == '\r' || strLine.back() == '\n')) {
                strLine.pop_back();
            }
            strExplicit = strLine;
        }
    }
    std::string strToken;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapIssueToken(strRoot, argv[2], bWrite, strToken, strError,
                                        strExplicit, &strWarning,
                                        bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "签发令牌失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        // 令牌明文仍只在既有签发输出里出现一次（stdout 是唯一通道，不进日志）。
        printQueuedJson({{"action", "bootstrap-token"},
                         {"token", strToken},
                         {"targets", {{"project_id", argv[2]}, {"can_write", bWrite}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("token: %s\nproject_id: %s\ncan_write: %s\n", strToken.c_str(),
                argv[2], bWrite ? "true" : "false");
    return 0;
}

// 列出项目的令牌摘要与权限，纯文本输出。
static int bootstrapListTokens(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 3) {
        std::fprintf(stderr, "用法: bootstrap-list-tokens <project_id>\n");
        return 2;
    }
    if (bJson || bIncludePending) {
        // 令牌列表没有 pending 语义：--include-pending 在这里是用法错误，不静默忽略。
        std::fprintf(stderr, "bootstrap-list-tokens 不支持 --json/--include-pending\n");
        return 2;
    }
    std::string strOut;
    if (sp::engine::bootstrapListTokensInfo(strRoot, argv[2], strOut, strError) != 0) {
        std::fprintf(stderr, "列示令牌失败: %s\n", strError.c_str());
        return 1;
    }
    std::fputs(strOut.c_str(), stdout);
    return 0;
}

// 列出项目；--include-pending 时附带队列中尚未应用的创建目标。
static int bootstrapListProjects(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 2 && !(bJson || bIncludePending)) {
        std::fprintf(stderr, "用法: bootstrap-list-projects [--json] [--include-pending]\n");
        return 2;
    }
    std::string strOut;
    if (bJson || bIncludePending) {
        // --include-pending：按序输出已应用项目 + 队列中更早的创建目标（不暴露载荷）。
        if (sp::engine::bootstrapListProjectsJson(strRoot, bIncludePending, strOut,
                                                  strError) != 0) {
            std::fprintf(stderr, "列示项目失败: %s\n", strError.c_str());
            return 1;
        }
        std::fputs(strOut.c_str(), stdout);
        return 0;
    }
    if (argc != 2) {
        std::fprintf(stderr, "用法: bootstrap-list-projects [--json] [--include-pending]\n");
        return 2;
    }
    if (sp::engine::bootstrapListProjects(strRoot, strOut, strError) != 0) {
        std::fprintf(stderr, "列示项目失败: %s\n", strError.c_str());
        return 1;
    }
    std::fputs(strOut.c_str(), stdout);
    return 0;
}

// 按摘要吊销单个令牌。
static int bootstrapRevokeToken(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 3) {
        std::fprintf(stderr, "用法: bootstrap-revoke-token <digest>\n");
        return 2;
    }
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapRevokeToken(strRoot, argv[2], strError, &strWarning,
                                         bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "吊销令牌失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", "bootstrap-revoke-token"},
                         {"targets", {{"digest", argv[2]}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("revoked: digest=%s\n", argv[2]);
    return 0;
}

// 吊销项目下全部令牌，输出吊销数量。
static int bootstrapRevokeAllTokens(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 3) {
        std::fprintf(stderr, "用法: bootstrap-revoke-all-tokens <project_id>\n");
        return 2;
    }
    std::string strOut;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapRevokeAllTokens(strRoot, argv[2], strOut, strError, &strWarning,
                                             bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "批量吊销失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", "bootstrap-revoke-all-tokens"},
                         {"targets", {{"project_id", argv[2]}, {"revoked", strOut}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("revoked: %s\n", strOut.c_str());
    return 0;
}

// 列出用户；--include-pending 时附带队列中尚未应用的创建目标。
static int bootstrapListUsers(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 2 && !(bJson || bIncludePending)) {
        std::fprintf(stderr, "用法: bootstrap-list-users [--json] [--include-pending]\n");
        return 2;
    }
    if (bJson || bIncludePending) {
        std::string strOut;
        if (sp::engine::bootstrapListUsersJson(strRoot, bIncludePending, strOut, strError) != 0) {
            std::fprintf(stderr, "列示用户失败: %s\n", strError.c_str());
            return 1;
        }
        std::fputs(strOut.c_str(), stdout);
        return 0;
    }
    std::string strOut;
    if (sp::engine::bootstrapListUsers(strRoot, strOut, strError) != 0) {
        std::fprintf(stderr, "列示用户失败: %s\n", strError.c_str());
        return 1;
    }
    std::fputs(strOut.c_str(), stdout);
    return 0;
}

// 只读本节点已应用的复制功能标记，输出到 stdout。
static int bootstrapFeatureStatus(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 2) {
        std::fprintf(stderr, "用法: bootstrap-feature-status\n");
        return 2;
    }
    std::string strOut;
    if (sp::engine::bootstrapFeatureStatus(strRoot, strOut, strError) != 0) {
        std::fprintf(stderr, "读取功能标记状态失败: %s\n", strError.c_str());
        return 1;
    }
    std::fputs(strOut.c_str(), stdout);
    return 0;
}

// 入队单步集群成员变更；同一时刻只允许一条在途变更。
static int bootstrapClusterMembershipCmd(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    const std::string strVoters = argValue("--voters");
    const std::string strLearners = argValue("--learners");
    const auto fnSplit = [](const std::string &strCsv) {
        std::vector<std::string> vOut;
        std::stringstream streamIn(strCsv);
        std::string strItem;
        while (std::getline(streamIn, strItem, ',')) {
            const size_t nFirst = strItem.find_first_not_of(" \t");
            const size_t nLast = strItem.find_last_not_of(" \t");
            if (nFirst == std::string::npos) {
                continue;
            }
            vOut.push_back(strItem.substr(nFirst, nLast - nFirst + 1));
        }
        return vOut;
    };
    const std::vector<std::string> vVoters = fnSplit(strVoters);
    const std::vector<std::string> vLearners = fnSplit(strLearners);
    if (vVoters.empty()) {
        std::fprintf(stderr,
                     "用法: %s --voters a,b[,c] [--learners d,e] [--json]\n"
                     "  单步成员变更（一次仅一条在途）；入队成功不等于已生效。\n",
                     strCmd.c_str());
        return 2;
    }
    std::string strOut;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapClusterMembership(strRoot, vVoters, vLearners, strOut, strError,
                                               &strWarning,
                                               bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "成员变更入队失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", strCmd},
                         {"targets", {{"voters", vVoters},
                                      {"learners", vLearners},
                                      {"admin_op_id", strOut}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("成员变更命令已入队（admin_op_id=%s）：%zu 个 voter、%zu 个 learner；"
                "服务启动后由 Leader 经 Raft 提交，入队成功不等于已生效。\n",
                strOut.c_str(), vVoters.size(), vLearners.size());
    return 0;
}

// 入队替换式退役（专用 op cluster_promote_replacement）：旧消费者不认识该 op，必须显式拒绝。
static int bootstrapClusterPromoteReplacementCmd(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    const auto fnSplit = [](const std::string &strCsv) {
        std::vector<std::string> vOut;
        std::stringstream streamIn(strCsv);
        std::string strItem;
        while (std::getline(streamIn, strItem, ',')) {
            const size_t nFirst = strItem.find_first_not_of(" \t");
            const size_t nLast = strItem.find_last_not_of(" \t");
            if (nFirst == std::string::npos) {
                continue;
            }
            vOut.push_back(strItem.substr(nFirst, nLast - nFirst + 1));
        }
        return vOut;
    };
    const std::string strRetired = argValue("--retired");
    const std::string strTarget = argValue("--target");
    const std::string strExpectedConfIndex = argValue("--expected-conf-index");
    const std::vector<std::string> vVoters = fnSplit(argValue("--voters"));
    const std::vector<std::string> vLearners = fnSplit(argValue("--learners"));
    if (strRetired.empty() || strTarget.empty() || strExpectedConfIndex.empty() ||
        vVoters.empty()) {
        std::fprintf(stderr,
                     "用法: %s --retired <old> --target <new> --expected-conf-index <uint64> "
                     "--voters a,b[,c] [--learners d,e] [--json]\n"
                     "  专用 op cluster_promote_replacement；入队成功不等于已生效。\n"
                     "  混跑/回退不支持：旧二进制可能对未知 op fail-stop。\n",
                     strCmd.c_str());
        return 2;
    }
    // 仅接受十进制无符号全字段：0 合法，负号/尾随文本/溢出/空都拒绝（无默认值）。
    // parseUint64 用 from_chars 要求消费完整字段，并拒绝 '-'、空串与超出 uint64 的数值。
    uint64_t u64ExpectedConfIndex = 0;
    try {
        u64ExpectedConfIndex = sp::parseUint64(strExpectedConfIndex, "--expected-conf-index");
    } catch (const std::exception &errorParse) {
        std::fprintf(stderr, "%s\n", errorParse.what());
        return 2;
    }
    std::string strOut;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapClusterPromoteReplacement(
            strRoot, strRetired, strTarget, u64ExpectedConfIndex, vVoters, vLearners, strOut,
            strError, &strWarning, bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "替换式成员变更入队失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", strCmd},
                         {"targets", {{"voters", vVoters},
                                      {"learners", vLearners},
                                      {"retired", strRetired},
                                      {"target", strTarget},
                                      {"expected_conf_index", u64ExpectedConfIndex},
                                      {"admin_op_id", strOut}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("替换式成员变更命令已入队（op=cluster_promote_replacement, admin_op_id=%s）："
                "retired=%s -> target=%s，expected_conf_index=%llu；%zu 个 voter、%zu 个 "
                "learner；服务启动后由 Leader 经 Raft 提交，入队成功不等于已生效。\n",
                strOut.c_str(), strRetired.c_str(), strTarget.c_str(),
                static_cast<unsigned long long>(u64ExpectedConfIndex), vVoters.size(),
                vLearners.size());
    return 0;
}

// 复制功能标记：启用走离线入队（改状态命令），节点启动后经 Raft 提交。
//
// - 退出码 0 只表示成功入队，不表示已生效。
// - 标记名在 --json 回执的 targets.feature、非 JSON 输出与 GET /v1/admin/features 的
//   响应字段里同名，运维据此在 CLI 与在线查询之间对账。
static int bootstrapEnableFeature(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 2) {
        std::fprintf(stderr, "用法: %s\n", strCmd.c_str());
        return 2;
    }
    const char *szFeature = strCmd == "bootstrap-enable-safe-blob-gc" ? "safe_blob_gc"
                            : strCmd == "bootstrap-enable-chunkref-index"
                                ? "chunkref_index"
                                : strCmd == "bootstrap-enable-conversion-cancel-resolution"
                                    ? "conversion_cancel_resolution"
                                    : strCmd == "bootstrap-enable-resumable-upload-assembly"
                                        ? "resumable_upload_assembly"
                                        : "credential_order_v1";
    std::string strOut;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    int nResult = 0;
    if (strCmd == "bootstrap-enable-safe-blob-gc") {
        nResult = sp::engine::bootstrapEnableSafeBlobGc(strRoot, strOut, strError, &strWarning,
                                                        bJson ? &vReceipts : nullptr);
    } else if (strCmd == "bootstrap-enable-chunkref-index") {
        nResult = sp::engine::bootstrapEnableChunkRefIndex(strRoot, strOut, strError,
                                                           &strWarning,
                                                           bJson ? &vReceipts : nullptr);
    } else if (strCmd == "bootstrap-enable-conversion-cancel-resolution") {
        nResult = sp::engine::bootstrapEnableConversionCancelResolution(
            strRoot, strOut, strError, &strWarning, bJson ? &vReceipts : nullptr);
    } else if (strCmd == "bootstrap-enable-resumable-upload-assembly") {
        nResult = sp::engine::bootstrapEnableResumableUploadAssembly(
            strRoot, strOut, strError, &strWarning, bJson ? &vReceipts : nullptr);
    } else {
        nResult = sp::engine::bootstrapEnableCredentialOrderV1(
            strRoot, strOut, strError, &strWarning, bJson ? &vReceipts : nullptr);
    }
    if (nResult != 0) {
        std::fprintf(stderr, "启用功能标记失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson(
            {{"action", strCmd}, {"targets", {{"feature", szFeature},
                                              {"admin_op_id", strOut}}}},
            vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("status: QUEUED\nfeature: %s\nadmin_op_id: %s\nqueue_seq: %llu\n", szFeature,
                strOut.c_str(),
                static_cast<unsigned long long>(vReceipts.empty()
                                                    ? 0
                                                    : vReceipts.front().m_u64Seq));
    return 0;
}

// 不可规范化块 GC 墓碑的显式处置入口（退出路径的处置半边）。
//
// - 只读本节点状态机取现场墓碑原文，钉住完整值 CAS 的预期值，再把
//   dispose_chunk_gc_tombstone（cv=3）入队；节点启动后经 Raft 提交。
// - 只读盘点用 inspect-state 的 chunk_gc_v2 分项：先盘点、后处置，两步都可审计。
static int bootstrapDisposeChunkGcTombstone(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc < 5) {
        std::fprintf(stderr,
                     "用法: bootstrap-dispose-chunk-gc-tombstone <chunk_id> "
                     "<delete|quarantine> <reason...>\n"
                     "  只处置**不可规范化**的旧 GC 墓碑（generation=0/缺字段/坏副本集合）。\n"
                     "  可规范化的墓碑必须走回填；本命令只写只读处置记录并删墓碑，"
                     "不动任何块文件。\n");
        return 2;
    }
    std::string strReason;
    for (int nArg = 4; nArg < argc; ++nArg) {
        if (!strReason.empty()) {
            strReason += " ";
        }
        strReason += argv[nArg];
    }
    std::string strOut;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapDisposeChunkGcTombstone(
            strRoot, argv[2], argv[3], strReason, strOut, strError, &strWarning,
            bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "墓碑处置入队失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", strCmd},
                         {"targets", {{"chunk_id", strOut}, {"mode", argv[3]}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("status: QUEUED\nchunk_id: %s\naction: %s\nqueue_seq: %llu\n",
                strOut.c_str(), argv[3],
                static_cast<unsigned long long>(vReceipts.empty()
                                                    ? 0
                                                    : vReceipts.front().m_u64Seq));
    return 0;
}

// 入队用户的禁用或启用；节点启动后经 Raft 提交。
static int bootstrapSetUserDisabled(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 3) {
        std::fprintf(stderr, "用法: %s <user_id>\n", strCmd.c_str());
        return 2;
    }
    const bool bDisable = strCmd == "bootstrap-disable-user";
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapSetUserDisabled(strRoot, argv[2], bDisable, strError,
                                             &strWarning, bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "更新用户状态失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        // 命中这条命令的是入队，不是"已禁用/已启用"：措辞必须区分（§10.1）。
        printQueuedJson({{"action", strCmd},
                         {"targets", {{"user_id", argv[2]}, {"disable", bDisable}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("queued: user_id=%s\n", argv[2]);
    return 0;
}

// 入队撤销某用户的全部会话。
static int bootstrapRevokeUserSessions(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 3) {
        std::fprintf(stderr, "用法: bootstrap-revoke-user-sessions <user_id>\n");
        return 2;
    }
    std::string strOut;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapRevokeUserSessions(strRoot, argv[2], strOut, strError,
                                                &strWarning, bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "吊销会话失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", "bootstrap-revoke-user-sessions"},
                         {"targets", {{"user_id", argv[2]}, {"revoked_sessions", strOut}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("queued_sessions: %s\n", strOut.c_str());
    return 0;
}

// 创建首个管理员账号（docs/ui-username-password-auth-design.md §7）。
//
// - 密码只从 stdin 读取（管道或 TTY 隐藏输入），绝不接受命令行参数。
// - 命令行与进程列表同机可读（/proc/<pid>/cmdline），也进 shell 历史。
static int bootstrapUser(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc < 3) {
        std::fprintf(stderr,
                     "用法: bootstrap-user <username> --project <id> [--write]... "
                     "[--display-name <name>] [--id <32hex>] [--admin]  (密码从 stdin 读取)\n");
        return 2;
    }
    std::vector<std::pair<std::string, bool>> vProjects;
    bool bAdmin = false;
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        const std::string strArg = argv[nIndex];
        if (strArg == "--admin") {
            bAdmin = true;
        }
        if (strArg == "--project" && nIndex + 1 < argc) {
            bool bWrite = false;
            // 紧随其后的 --write 作用于该项目。
            if (nIndex + 2 < argc && std::string(argv[nIndex + 2]) == "--write") {
                bWrite = true;
            }
            vProjects.emplace_back(argv[nIndex + 1], bWrite);
        }
    }
    if (vProjects.empty()) {
        std::fprintf(stderr, "至少需要一个 --project <id>\n");
        return 2;
    }
    std::string strPassword;
    strPassword = readPasswordLine();
    if (strPassword.empty()) {
        std::fprintf(stderr, "未能从 stdin 读取密码\n");
        return 2;
    }
    std::string strUserId;
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapCreateUser(strRoot, argv[2], strPassword,
                                        argValue("--display-name"), vProjects, strUserId,
                                        strError, argValue("--id"), &strWarning, bAdmin,
                                        bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "创建用户失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        // 建用户与逐项目授权是多条依赖命令：commands 必须返回全部 ID 与序号。
        sp::Json jsProjectIds = sp::Json::array();
        for (const auto &[strProjectId, bWrite] : vProjects) {
            jsProjectIds.push_back(
                {{"project_id", strProjectId}, {"can_write", bWrite}});
        }
        printQueuedJson({{"action", "bootstrap-user"},
                         {"targets", {{"user_id", strUserId},
                                      {"username", argv[2]},
                                      {"admin", bAdmin},
                                      {"projects", jsProjectIds}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("user_id: %s\nusername: %s\nadmin: %s\n", strUserId.c_str(), argv[2],
                bAdmin ? "true" : "false");
    return 0;
}

// 入队用户与项目的授权。
static int bootstrapGrantProject(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc < 4) {
        std::fprintf(stderr,
                     "用法: bootstrap-grant-project <user_id> <project_id> [--write]\n");
        return 2;
    }
    bool bWrite = false;
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        if (std::string(argv[nIndex]) == "--write") {
            bWrite = true;
        }
    }
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapGrantUserProject(strRoot, argv[2], argv[3], bWrite, strError,
                                              &strWarning,
                                              bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "授权失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", "bootstrap-grant-project"},
                         {"targets", {{"user_id", argv[2]},
                                      {"project_id", argv[3]},
                                      {"can_write", bWrite}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("user_id: %s\nproject_id: %s\n", argv[2], argv[3]);
    return 0;
}

// 入队撤销用户与项目的授权。
static int bootstrapRevokeProject(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 4) {
        std::fprintf(stderr, "用法: bootstrap-revoke-project <user_id> <project_id>\n");
        return 2;
    }
    std::vector<sp::engine::AdminQueueReceipt> vReceipts;
    if (sp::engine::bootstrapRevokeUserProject(strRoot, argv[2], argv[3], strError,
                                               &strWarning,
                                               bJson ? &vReceipts : nullptr) != 0) {
        std::fprintf(stderr, "撤销授权失败: %s\n", strError.c_str());
        return 1;
    }
    if (bJson) {
        printQueuedJson({{"action", "bootstrap-revoke-project"},
                         {"targets", {{"user_id", argv[2]}, {"project_id", argv[3]}}}},
                        vReceipts);
        return 0;
    }
    flushWarning();
    std::printf("queued: user_id=%s project_id=%s\n", argv[2], argv[3]);
    return 0;
}

// 项目记录键空间迁移（package/<id>/meta → project/<id>）的显式离线路径。
//
// - 引擎启动时会在 Raft 恢复之后自动执行同一迁移；本子命令要求停机、打印将迁移的记录
//   清单，并支持 --dry-run。
// - 迁移删除旧键后不可降级：旧二进制读不到项目记录（bootstrap-list-projects 为空，
//   issue-token 与 create-user 报项目不存在）。
// - 回滚必须恢复升级前的冷备份。
static int migrateState(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    bool bDryRun = false;
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        if (std::string(argv[nIndex]) == "--dry-run") {
            bDryRun = true;
        } else {
            std::fprintf(stderr, "用法: migrate-state [--dry-run]\n");
            return 2;
        }
    }
    std::fprintf(stderr,
                 "警告：本迁移把项目记录从 package/<id>/meta 搬到 project/<id> 并删除旧键；\n"
                 "      迁移后**不可降级**——旧二进制将读不到项目记录。回滚需恢复升级前的冷备份。\n"
                 "      引擎启动时会自动执行同一迁移；本子命令为显式离线路径（须停机）。\n");
    try {
        sp::Config config = sp::Config::fromEnv();
        sp::engine::MetaState state(config, config.m_strNodeId);
        state.open();
        const auto migration = state.migrateProjectKeys(bDryRun);
        if (!migration.m_bOk) {
            state.close();
            std::fprintf(stderr, "迁移失败（未改动任何键，请查日志）\n");
            return 1;
        }
        for (const std::string &strProjectId : migration.m_vProjectIds) {
            std::printf("migrate: %s\n", strProjectId.c_str());
        }
        // dry-run 不写任何键，m_u64Migrated 恒为 0；清单长度才是"将迁移"条数。
        std::printf("%s: %llu\n", bDryRun ? "would_migrate" : "migrated",
                    static_cast<unsigned long long>(bDryRun
                                                        ? migration.m_vProjectIds.size()
                                                        : migration.m_u64Migrated));
        state.close();
    } catch (const std::exception &errorException) {
        std::fprintf(stderr, "迁移失败（节点应处于停机状态）: %s\n", errorException.what());
        return 1;
    }
    return 0;
}

// 清单路径存量审计：统计存量清单里非法单路径、重复与前缀冲突的数量。
//
// - 报告只有计数，无业务值；不做任何修复，也不因发现存量非法路径而失败：入口校验只
//   作用于新提交，历史读取、旧日志重放与快照恢复不被追溯拒绝。
// - 须先停服务（取同一把实例锁）。
// - 退出码：0 扫描完成，2 扫描完成但未在停机窗口取得实例锁，1 扫描未完成。
static int auditManifests(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 2) {
        std::fprintf(stderr, "用法: storage-server audit-manifests\n"
                             "  Manifest 路径存量审计（只读统计，须先停止服务）。\n");
        return 2;
    }
    try {
        const sp::Config config = sp::Config::fromEnv();
        const sp::engine::ManifestPathAudit audit =
            sp::engine::auditOfflineManifestPaths(config);
        for (const char *szSection : {"meta_state", "manifest_paths", "overall"}) {
            if (!audit.m_jsSections.contains(szSection)) {
                continue;
            }
            std::printf("%s: %s\n", szSection,
                        sp::canonicalJson(audit.m_jsSections[szSection]).c_str());
        }
        if (!audit.m_bComplete) {
            std::fprintf(stderr, "审计未完成（须先停止服务）: %s\n", audit.m_strError.c_str());
        } else if (!audit.m_bLockHeld) {
            std::fprintf(stderr, "审计未在停机窗口执行: %s\n", audit.m_strError.c_str());
        }
        return audit.m_nExitCode;
    } catch (const std::exception &errorException) {
        std::fprintf(stderr, "审计失败（须先停止服务）: %s\n", errorException.what());
        return 1;
    }
}

// 只读检测工具：分开报告 MetaState 与快照的健康状况。
//
// - 供停机后的现场判断与修复后复验使用。
// - 只读：不建目录与 CF、不迁移项目、不恢复快照、不写业务键，也不自动执行
//   rebuild-snapshot 或 repair-snapshot。
// - 退出码：0 完成且健康，2 完成但异常，1 检测未完成（目录或库缺失、扫描错误）；
//   绝不返回全零健康报告。
static int inspectState(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    (void)argc;  // 无参数
    try {
        const sp::Config config = sp::Config::fromEnv();
        const sp::engine::OfflineInspection inspection =
            sp::engine::inspectOfflineState(config);
        // 分项说明，全部逐行输出：
        // - blob_gc：safe_blob_gc 启用前的只读检查（§4.3），确认没有存活的 Manifest
        //   引用缺失或墓碑 Blob。
        // - cancel_resolution：启用边界前的历史记录只读诊断（§9），统计 FAILED 且
        //   cancel_requested=true 的存量记录（脱敏）；只诊断，不批量改写历史结果，
        //   也不因此把 overall 判为异常。
        // - chunk_gc_v2：不可规范化墓碑的迁移盘点（只读、脱敏），列出数量与样本，供运维
        //   决定是否用 dispose_chunk_gc_tombstone 显式处置；本分项不自动修复，也不因存在
        //   这类墓碑把 overall 判为异常。
        // - membership：成员配置只读分项（source、drift、downgrade_blocked）。
        for (const char *szSection : {"meta_state", "snapshot", "raft_log", "blob_gc",
                                      "cancel_resolution", "chunk_gc_v2", "membership",
                                      "overall"}) {
            if (!inspection.m_jsSections.contains(szSection)) {
                continue;
            }
            std::printf("%s: %s\n", szSection,
                        sp::canonicalJson(inspection.m_jsSections[szSection]).c_str());
        }
        if (!inspection.m_bComplete) {
            std::fprintf(stderr, "检测未完成（节点应处于停机状态）: %s\n",
                         inspection.m_strError.c_str());
        }
        return inspection.m_nExitCode;
    } catch (const std::exception &errorException) {
        std::fprintf(stderr, "检测失败（节点应处于停机状态）: %s\n", errorException.what());
        return 1;
    }
}

// 存量数据处置情况 A/B：从完好的 MetaState 重新导出快照覆盖旧快照。
//
// - 必须先停服务：取 STORAGE_ROOT 的实例锁（与服务同一把 flock），拿不到即拒绝。
// - 以只读方式校验 MetaState 一致性；坏键、坏值或无法判定的键非零即拒绝重建，且不写
//   任何键。
// - 绝不从已损坏的快照文本重建（情况 C/D 与 repair-snapshot 不在这里）。
// - 退出码同 inspect-state：0 完成且健康，2 完成但异常，1 重建未完成。
static int rebuildSnapshot(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    if (argc != 2) {
        std::fprintf(stderr,
                     "用法: storage-server rebuild-snapshot\n"
                     "  从本节点完好的 MetaState 重新导出快照（须先停止服务）。\n");
        return 2;
    }
    try {
        const sp::Config config = sp::Config::fromEnv();
        const sp::engine::OfflineSnapshotRebuild rebuild =
            sp::engine::rebuildOfflineSnapshot(config);
        for (const char *szSection :
             {"meta_state", "raft_log", "snapshot_before", "snapshot_after", "overall"}) {
            if (!rebuild.m_jsReport.contains(szSection)) {
                continue;
            }
            std::printf("%s: %s\n", szSection,
                        sp::canonicalJson(rebuild.m_jsReport[szSection]).c_str());
        }
        if (!rebuild.m_bComplete) {
            std::fprintf(stderr, "重建未完成（须先停止服务）: %s\n",
                         rebuild.m_strError.c_str());
        }
        return rebuild.m_nExitCode;
    } catch (const std::exception &errorException) {
        std::fprintf(stderr, "重建失败（须先停止服务）: %s\n", errorException.what());
        return 1;
    }
}

// 存量数据处置情况 D（最后手段）：从已损坏的快照文本重建四个数值键族的键。
//
// - 默认只报告（dry-run），不写任何文件；--apply 才把重建结果写成 v2 快照正文并交给
//   正常启动（restore 加日志重放）。
// - 拒绝条件与 rebuild-snapshot 同一套：未停服务（同一把实例锁）、边界或日志不自洽、
//   安装标记未完成、重建后键冲突、损坏键不属于四个数值键族。任一成立都退出 2 且现场
//   逐字节不变。
// - 残余风险（删除与更新可能丢失、已删除的记录可能复活）见报告的 residual_risk 分项。
static int repairSnapshot(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    bool bApply = false;
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        const std::string strArg = argv[nIndex];
        if (strArg == "--apply" || strArg == "--confirm") {
            bApply = true;
        } else {
            std::fprintf(stderr,
                         "用法: storage-server repair-snapshot [--apply|--confirm]\n"
                         "  默认只报告（dry-run，不写任何文件）；--apply 才写回 v2 快照。\n");
            return 2;
        }
    }
    if (bApply) {
        std::fprintf(stderr,
                     "警告：本工具只重建四个数值键族的键，**不**重放/不回滚日志，也不还原\n"
                     "      已被替换掉的字节。残余风险：污染发生到该快照之间，针对这些记录的\n"
                     "      删除与更新可能丢失、已删除的记录可能复活。仅在读过差异报告并由\n"
                     "      业务方确认后使用；启用（随后启动服务）前先冷备份 STORAGE_ROOT。\n");
    }
    try {
        const sp::Config config = sp::Config::fromEnv();
        const sp::engine::OfflineSnapshotRepair repair =
            sp::engine::repairOfflineSnapshot(config, bApply);
        for (const char *szSection : {"legacy_snapshot", "raft_log", "key_families", "conflicts",
                                      "residual_risk", "snapshot_after", "overall"}) {
            if (!repair.m_jsReport.contains(szSection)) {
                continue;
            }
            std::printf("%s: %s\n", szSection,
                        sp::canonicalJson(repair.m_jsReport[szSection]).c_str());
        }
        if (!repair.m_bComplete) {
            std::fprintf(stderr, "修复未完成（须先停止服务）: %s\n", repair.m_strError.c_str());
        }
        return repair.m_nExitCode;
    } catch (const std::exception &errorException) {
        std::fprintf(stderr, "修复失败（须先停止服务）: %s\n", errorException.what());
        return 1;
    }
}

// 离线只读队列诊断（须停机）。
//
// - 退出码与 audit-manifests、rebuild-snapshot 同口径：0 完成，2 未取得实例锁
//   （服务运行中），1 未完成。
// - 参数错误一律返回 2，并在打开任何库之前返回：错误的命令行绝不写任何键。
static int inspectAdminQueue(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    static const std::set<std::string> kSetKnownStates = {"pending", "applied", "failed",
                                                           "blocked", "acked"};
    std::vector<std::string> vStates;
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        const std::string strArg = argv[nIndex];
        if (strArg != "--status" || nIndex + 1 >= argc) {
            std::fprintf(stderr,
                         "用法: storage-server inspect-admin-queue "
                         "[--status pending|applied|failed|blocked|acked] [--json]\n"
                         "  只读列出本节点管理命令队列（须先停止服务）。\n");
            return 2;
        }
        const std::string strState = argv[++nIndex];
        if (kSetKnownStates.count(strState) == 0) {
            std::fprintf(stderr, "非法 --status 取值: %s\n"
                                 "  允许：pending / applied / failed / blocked / acked\n",
                         strState.c_str());
            return 2;
        }
        vStates.push_back(strState);
    }
    try {
        const sp::Config config = sp::Config::fromEnv();
        const sp::engine::AdminQueueInspection inspection =
            sp::engine::inspectOfflineAdminQueue(config, vStates);
        if (!bJson) {
            const sp::Json jsEntries =
                inspection.m_jsReport.value("entries", sp::Json::array());
            const auto fnField = [](const sp::Json &jsEntry, const char *szKey) {
                if (!jsEntry.contains(szKey) || jsEntry[szKey].is_null()) {
                    return std::string("-");
                }
                if (jsEntry[szKey].is_string()) {
                    return jsEntry[szKey].get<std::string>();
                }
                return jsEntry[szKey].dump();
            };
            for (const auto &jsEntry : jsEntries) {
                // 逐个取到局部变量再传：可变参数不接受 std::string 对象（-Wformat）。
                const std::string strSeq = fnField(jsEntry, "seq");
                const std::string strOp = fnField(jsEntry, "op");
                const std::string strState = fnField(jsEntry, "state");
                const std::string strCode = fnField(jsEntry, "code");
                const std::string strTarget = fnField(jsEntry, "target");
                const std::string strEnqueuedAt = fnField(jsEntry, "enqueued_at_ms");
                const std::string strAppliedAt = fnField(jsEntry, "applied_at_ms");
                const std::string strFirstSeen = fnField(jsEntry, "first_seen_ms");
                const std::string strUpdatedAt = fnField(jsEntry, "updated_at_ms");
                const std::string strAckedAt = fnField(jsEntry, "acked_at_ms");
                const std::string strAckedBy = fnField(jsEntry, "acked_by");
                const std::string strHeadBlocked = fnField(jsEntry, "head_blocked");
                std::printf(
                    "seq=%s op=%s state=%s code=%s target=%s enqueued_at_ms=%s "
                    "applied_at_ms=%s first_seen_ms=%s updated_at_ms=%s acked_at_ms=%s "
                    "acked_by=%s head_blocked=%s\n",
                    strSeq.c_str(), strOp.c_str(), strState.c_str(), strCode.c_str(),
                    strTarget.c_str(), strEnqueuedAt.c_str(), strAppliedAt.c_str(),
                    strFirstSeen.c_str(), strUpdatedAt.c_str(), strAckedAt.c_str(),
                    strAckedBy.c_str(), strHeadBlocked.c_str());
            }
            std::printf("head_blocked: %s\n",
                        inspection.m_jsReport.value("head_blocked_seq", sp::Json(nullptr))
                            .dump()
                            .c_str());
            std::printf("counts: %s\n",
                        sp::canonicalJson(
                            inspection.m_jsReport.value("counts", sp::Json::object()))
                            .c_str());
            std::printf("overall: %s\n",
                        sp::canonicalJson(
                            inspection.m_jsReport.value("overall", sp::Json::object()))
                            .c_str());
        } else {
            std::printf("%s\n", sp::dumpJson(inspection.m_jsReport).c_str());
        }
        if (!inspection.m_bComplete) {
            std::fprintf(stderr, "诊断未完成（节点应处于停机状态）: %s\n",
                         inspection.m_strError.c_str());
        }
        return inspection.m_nExitCode;
    } catch (const std::exception &errorException) {
        std::fprintf(stderr, "诊断失败（须先停止服务）: %s\n", errorException.what());
        return 1;
    }
}

// 确认处置队列条目（须停机，取同一把实例锁）。
//
// - 只接受 blocked 与 failed 条目：归档失败结果、移除原条目、移除诊断在同一 sync
//   WriteBatch 内完成，幂等且不改首次确认时间。
// - pending、applied 与未知序号一律明确失败。
// - 不自动重试，也不丢弃业务命令：要完成原动作必须修正条件后用新的 admin_op_id 重新入队。
static int ackAdminQueueFailure(BootstrapContext &ctx) {
    [[maybe_unused]] const int argc = ctx.m_nArgc;
    [[maybe_unused]] char **argv = ctx.m_pArgv;
    [[maybe_unused]] const std::string &strRoot = ctx.m_strRoot;
    [[maybe_unused]] std::string &strError = ctx.m_strError;
    [[maybe_unused]] std::string &strWarning = ctx.m_strWarning;
    [[maybe_unused]] const bool bJson = ctx.m_bJson;
    [[maybe_unused]] const bool bIncludePending = ctx.m_bIncludePending;
    [[maybe_unused]] const std::string strCmd = argv[1];
    [[maybe_unused]] auto flushWarning = [&ctx]() { ctx.flushWarning(); };
    [[maybe_unused]] auto argValue = [&ctx](const std::string &strFlag) {
        return ctx.argValue(strFlag);
    };
    [[maybe_unused]] auto printQueuedJson = [&ctx](const sp::Json &jsFields,
                                                   const auto &vReceipts) {
        ctx.printQueuedJson(jsFields, vReceipts);
    };
    uint64_t u64Seq = 0;
    std::string strAdminOpId;
    bool bHasSeq = false;
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        const std::string strArg = argv[nIndex];
        if (strArg == "--seq") {
            if (nIndex + 1 >= argc || bHasSeq) {
                std::fprintf(stderr, "用法: storage-server ack-admin-queue-failure "
                                     "--seq <N> [--admin-op-id <32hex>] [--json]\n");
                return 2;
            }
            const std::string strValue = argv[++nIndex];
            bool bValid = !strValue.empty();
            for (const char cChar : strValue) {
                if (cChar < '0' || cChar > '9') {
                    bValid = false;
                    break;
                }
            }
            if (bValid) {
                try {
                    size_t nParsed = 0;
                    const unsigned long long u64Value = std::stoull(strValue, &nParsed);
                    bValid = nParsed == strValue.size() && u64Value > 0;
                    u64Seq = static_cast<uint64_t>(u64Value);
                } catch (const std::exception &) {
                    bValid = false;
                }
            }
            if (!bValid) {
                std::fprintf(stderr, "非法 --seq: %s（须为正整数序号）\n", strValue.c_str());
                return 2;
            }
            bHasSeq = true;
            continue;
        }
        if (strArg == "--admin-op-id") {
            if (nIndex + 1 >= argc) {
                std::fprintf(stderr, "用法: storage-server ack-admin-queue-failure "
                                     "--seq <N> [--admin-op-id <32hex>] [--json]\n");
                return 2;
            }
            strAdminOpId = argv[++nIndex];
            continue;
        }
        std::fprintf(stderr, "用法: storage-server ack-admin-queue-failure "
                             "--seq <N> [--admin-op-id <32hex>] [--json]\n"
                             "  确认处置 blocked/failed 队列条目（须先停止服务）。\n");
        return 2;
    }
    if (!bHasSeq) {
        std::fprintf(stderr, "用法: storage-server ack-admin-queue-failure "
                             "--seq <N> [--admin-op-id <32hex>] [--json]\n"
                             "  确认处置 blocked/failed 队列条目（须先停止服务）。\n");
        return 2;
    }
    try {
        const sp::Config config = sp::Config::fromEnv();
        const sp::engine::AdminQueueAck ack =
            sp::engine::ackOfflineAdminQueueFailure(config, u64Seq, strAdminOpId);
        if (bJson) {
            std::printf("%s\n", sp::dumpJson(ack.m_jsReport).c_str());
        } else {
            const sp::Json &jsReport = ack.m_jsReport;
            const auto fnField = [&jsReport](const char *szKey) {
                if (!jsReport.contains(szKey) || jsReport[szKey].is_null()) {
                    return std::string("-");
                }
                if (jsReport[szKey].is_string()) {
                    return jsReport[szKey].get<std::string>();
                }
                return jsReport[szKey].dump();
            };
            const std::string strSeq = fnField("seq");
            const std::string strState = fnField("state");
            const std::string strAckedAt = fnField("acked_at_ms");
            const std::string strFirstAckedAt = fnField("first_acked_at_ms");
            const std::string strAckedBy = fnField("acked_by");
            const std::string strAckSource = fnField("ack_source");
            const std::string strIdempotent = fnField("idempotent");
            std::printf(
                "seq=%s state=%s acked_at_ms=%s first_acked_at_ms=%s acked_by=%s "
                "ack_source=%s idempotent=%s\n",
                strSeq.c_str(), strState.c_str(), strAckedAt.c_str(),
                strFirstAckedAt.c_str(), strAckedBy.c_str(), strAckSource.c_str(),
                strIdempotent.c_str());
            std::printf("overall: %s\n",
                        sp::canonicalJson(
                            jsReport.value("overall", sp::Json::object()))
                            .c_str());
        }
        if (!ack.m_bComplete) {
            std::fprintf(stderr, "确认处置未完成: %s\n", ack.m_strError.c_str());
        }
        return ack.m_nExitCode;
    } catch (const std::exception &errorException) {
        std::fprintf(stderr, "确认处置失败（须先停止服务）: %s\n", errorException.what());
        return 1;
    }
}

}  // namespace

// 集群拓扑子命令：解析 --action/--base-nodes/--nodes/--task 后交给引擎。
static int bootstrapTopologyCmd(BootstrapContext &ctx) {
    const auto splitNodes = [](const std::string &strCsv) {
        std::vector<std::string> vNodes;
        size_t nStart = 0;
        while (nStart < strCsv.size()) {
            const size_t nEnd = strCsv.find(',', nStart);
            vNodes.push_back(strCsv.substr(nStart, nEnd == std::string::npos ? nEnd : nEnd - nStart));
            if (nEnd == std::string::npos) break;
            nStart = nEnd + 1;
        }
        return vNodes;
    };
    try {
        const sp::Config config = sp::Config::fromEnv();
        std::string strOut;
        const int nCode = sp::engine::bootstrapTopology(config, ctx.argValue("--action"),
            splitNodes(ctx.argValue("--base-nodes")), splitNodes(ctx.argValue("--nodes")),
            ctx.argValue("--task"), strOut, ctx.m_strError);
        if (nCode != 0) std::fprintf(stderr, "%s\n", ctx.m_strError.c_str());
        else std::printf("%s\n", strOut.c_str());
        return nCode;
    } catch (const std::exception &errorOperation) {
        std::fprintf(stderr, "%s\n", errorOperation.what());
        return 1;
    }
}

// 引导与离线运维子命令入口：解析全局开关后按子命令名分派。
//
// - 要求已设置 STORAGE_ROOT，缺失即用法错误。
// - 改状态命令若只在本节点生效（无快照但日志非空），引擎经 pstrWarning 回传警告，
//   统一打到 stderr；stdout 的 field: value 行保持不变，sp_admin 的解析依赖它。
// - --json 时 stdout 只有一行 JSON，底层告警随回执的 warning 字段返回，不再重复打
//   stderr；--include-pending 只对 list-* 生效，额外输出队列中更早的创建目标。
int runBootstrapInner(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "用法: storage-server bootstrap-<子命令> ...\n");
        return 2;
    }
    std::string strRoot;
    if (const char *szRoot = std::getenv("STORAGE_ROOT")) {
        strRoot = szRoot;
    }
    if (strRoot.empty()) {
        std::fprintf(stderr, "需要设置 STORAGE_ROOT\n");
        return 2;
    }
    const std::string strCmd = argv[1];
    std::string strError;
    // 机器可读输出开关（§10.1/§10.2）：
    // - --json：stdout 只有一行 JSON，底层告警随回执的 warning 字段返回。
    // - --include-pending：只对 list-* 生效，额外输出队列中更早的创建目标。
    bool bJson = false;
    bool bIncludePending = false;
    for (int nIndex = 2; nIndex < argc; ++nIndex) {
        const std::string strArg = argv[nIndex];
        if (strArg == "--json") {
            bJson = true;
        }
        if (strArg == "--include-pending") {
            bIncludePending = true;
        }
    }
    // --json 与 --include-pending 都是无值开关。
    //
    // - 处理方式是先把位置参数压缩到 argv 前部并缩小 argc。
    // - 这样下面所有 argc 与 argv[i] 的检查与取值在开关出现时仍然正确。
    // - 开关位置无关：sp-admin 统一追加在末尾，人工调用放在前面也不会被当成参数值。
    {
        int nOut = 2;
        for (int nIndex = 2; nIndex < argc; ++nIndex) {
            const std::string strArg = argv[nIndex];
            if (strArg == "--json" || strArg == "--include-pending") {
                continue;
            }
            argv[nOut++] = argv[nIndex];
        }
        argc = nOut;
    }
    std::string strWarning;
    BootstrapContext ctx{argc, argv, strRoot, strError, strWarning, bJson, bIncludePending};

    // 子命令 -> 处理器（一个主题一个函数；重复命令共享同一处理器）。
    const std::map<std::string, int (*)(BootstrapContext &)> mapHandlers = {
        {"bootstrap-topology", bootstrapTopologyCmd},
        {"bootstrap-project", bootstrapProject},
        {"bootstrap-token", bootstrapToken},
        {"bootstrap-list-tokens", bootstrapListTokens},
        {"bootstrap-list-projects", bootstrapListProjects},
        {"bootstrap-revoke-token", bootstrapRevokeToken},
        {"bootstrap-revoke-all-tokens", bootstrapRevokeAllTokens},
        {"bootstrap-list-users", bootstrapListUsers},
        {"bootstrap-feature-status", bootstrapFeatureStatus},
        {"bootstrap-enable-safe-blob-gc", bootstrapEnableFeature},
        {"bootstrap-enable-chunkref-index", bootstrapEnableFeature},
        {"bootstrap-enable-conversion-cancel-resolution", bootstrapEnableFeature},
        {"bootstrap-enable-resumable-upload-assembly", bootstrapEnableFeature},
        {"bootstrap-enable-credential-order-v1", bootstrapEnableFeature},
        {"bootstrap-cluster-membership", bootstrapClusterMembershipCmd},
        {"bootstrap-cluster-promote-replacement", bootstrapClusterPromoteReplacementCmd},
        {"bootstrap-dispose-chunk-gc-tombstone", bootstrapDisposeChunkGcTombstone},
        {"bootstrap-disable-user", bootstrapSetUserDisabled},
        {"bootstrap-enable-user", bootstrapSetUserDisabled},
        {"bootstrap-revoke-user-sessions", bootstrapRevokeUserSessions},
        {"bootstrap-user", bootstrapUser},
        {"bootstrap-grant-project", bootstrapGrantProject},
        {"bootstrap-revoke-project", bootstrapRevokeProject},
        {"migrate-state", migrateState},
        {"audit-manifests", auditManifests},
        {"inspect-state", inspectState},
        {"rebuild-snapshot", rebuildSnapshot},
        {"repair-snapshot", repairSnapshot},
        {"inspect-admin-queue", inspectAdminQueue},
        {"ack-admin-queue-failure", ackAdminQueueFailure},
    };
    const auto iterHandler = mapHandlers.find(strCmd);
    if (iterHandler != mapHandlers.end()) {
        return iterHandler->second(ctx);
    }

    std::fprintf(stderr, "未知引导子命令: %s\n", strCmd.c_str());
    return 2;
}

// 执行引导子命令并按 §8.5 决定是否留痕。
//
// - 离线账号操作（创建、禁用、启用、授权、撤销、撤销会话）统一在这里留痕。
// - 只读与要求"失败时现场逐字节不变"的工具不留痕：inspect-state、rebuild-snapshot、
//   repair-snapshot、inspect-admin-queue，以及只读的拓扑状态查询。
// - 审计行写在 STORAGE_ROOT 下，对这类工具而言本身就是改动，会与只读约定冲突。
int runBootstrap(int argc, char **argv) {
    const int nCode = runBootstrapInner(argc, argv);
    // 留痕判据只看子命令：只读工具与修复工具的审计行本身就是对现场的改动。
    const char *szRoot = std::getenv("STORAGE_ROOT");
    const std::string strSub = argc >= 2 ? std::string(argv[1]) : std::string();
    bool bTopologyStatus = false;
    if (strSub == "bootstrap-topology") {
        for (int nArg = 2; nArg + 1 < argc; ++nArg) {
            if (std::string(argv[nArg]) == "--action") {
                const std::string strAction = argv[nArg + 1];
                bTopologyStatus = strAction == "placement-status" || strAction == "repair-status";
                break;
            }
        }
    }
    if (szRoot != nullptr && strSub != "inspect-state" && strSub != "rebuild-snapshot" &&
        strSub != "repair-snapshot" && strSub != "inspect-admin-queue" &&
        !bTopologyStatus) {
        sp::engine::auditBootstrapOperation(szRoot, argc, argv, nCode);
    }
    return nCode;
}

void printUsage(std::FILE *fileOut) {
    std::fprintf(
        fileOut,
        "用法: storage-server [--version | --help]\n"
        "      storage-server <离线子命令> [参数...]\n"
        "\n"
        "无参数时按环境变量配置启动服务；信息参数与离线子命令在读取配置前处理。\n"
        "离线子命令: bootstrap-*、inspect-state、migrate-state、rebuild-snapshot、\n"
        "            repair-snapshot、audit-manifests、inspect-admin-queue、\n"
        "            ack-admin-queue-failure\n");
}

// 进程入口：先分派信息参数与离线子命令，再装配并运行服务。
int main(int argc, char **argv) {
    // 信息参数与未知参数必须在配置解析、日志目录创建和实例锁之前处理：
    // `storage-server --version` 只打印版本，不能因为“参数走正常启动分支”而创建
    // raft/、meta/、instance.lock 或监听端口。
    if (argc >= 2) {
        const std::string strArg = argv[1];
        if (strArg == "--version" || strArg == "-V") {
            if (argc != 2) {
                std::fprintf(stderr, "错误：--version 不接受额外参数。\n");
                printUsage(stderr);
                return 2;
            }
            std::printf("storage-server %s\n", kServerVersion);
            return 0;
        }
        if (strArg == "--help" || strArg == "-h") {
            if (argc != 2) {
                std::fprintf(stderr, "错误：--help 不接受额外参数。\n");
                printUsage(stderr);
                return 2;
            }
            printUsage(stdout);
            return 0;
        }
        // 引导与离线运维子命令在配置解析之前处理：它们不依赖监听端口、TLS 等运行配置。
        // inspect-state 只读检测，migrate-state 迁移键空间，rebuild-snapshot 重建快照
        // （情况 A/B），repair-snapshot 重建损坏快照的键（情况 D，默认 dry-run）。
        if (strArg.rfind("bootstrap-", 0) == 0 || strArg == "inspect-state" ||
            strArg == "migrate-state" || strArg == "rebuild-snapshot" ||
            strArg == "repair-snapshot" || strArg == "audit-manifests" ||
            strArg == "inspect-admin-queue" || strArg == "ack-admin-queue-failure") {
            return runBootstrap(argc, argv);
        }
        // 其它任何参数都不是服务启动语义：直接按用法错误返回，绝不落入正常启动分支。
        std::fprintf(stderr, "错误：未知参数 '%s'。\n", strArg.c_str());
        printUsage(stderr);
        return 2;
    }
    sp::Config config;
    try {
        config = sp::Config::fromEnv();
    } catch (const std::exception &errorException) {
        std::fprintf(stderr, "配置错误: %s\n", errorException.what());
        return 1;
    }

    sp::logConfigure(config.m_strLogPath, config.m_strAuditLogPath, sp::logLevelFromEnv());
    sp::logInfo("server.starting", {{"root", config.m_pathRoot.string()},
                                    {"port", config.m_nPort},
                                    {"address", config.m_strListenAddress},
                                    {"backend", "distributed"}});

    try {
        sp::ApiService api(config);

        // 单实例独占锁：重复实例直接失败（设计文档 §5）。
        // 数据目录由引擎管理，实例锁落在 STORAGE_ROOT 下。
        sp::InstanceLock lockInstance(api.store().instanceLockPath());

        // 启动引擎（Raft 选举、状态机、ChunkStore）。
        std::string strEngineError;
        if (!api.startEngine(strEngineError)) {
            sp::logError("server.engine_start_failed", {{"error", strEngineError}});
            sp::logShutdown();
            return 1;
        }

        sp::Router router = api.buildRouter();
        sp::Server server(config, std::move(router), api, &api.store());
        server.start();

        // 信号自管道与统一停止线程：handler 只写字节（async-signal-safe），常规线程
        // 读管道后调用 server.stop()。stop 会加锁、join 与 sleep，不能在信号上下文执行。
        if (::pipe2(g_arrSignalFd, O_CLOEXEC) != 0) { 
            sp::logError("server.signal_pipe_failed", {{"error", std::strerror(errno)}});
            sp::logShutdown();
            return 1;
        }

        struct sigaction actionStop {};
        actionStop.sa_handler = handleSignal;
        ::sigaction(SIGINT, &actionStop, nullptr);
        ::sigaction(SIGTERM, &actionStop, nullptr);
        ::signal(SIGPIPE, SIG_IGN);

        std::thread threadStopper([&server] {
            char cByte = 0;
            for (;;) {
                const ssize_t nRead = ::read(g_arrSignalFd[0], &cByte, 1);
                if (nRead > 0 || (nRead < 0 && errno != EINTR)) {
                    break;
                }
                if (nRead < 0) {
                    continue;  // EINTR：重试。
                }
            }
            server.stop();
        });
        // 共享游标与派生缓存的任务留在同一域；不同域各自计时，不相互等待。
        sp::PeriodicTasks maintenance;
        for (const std::string strDomain : {"uploads", "gc", "sessions", "repair", "snapshot", "ai"}) {
            maintenance.add(std::chrono::seconds(config.m_nExpireSweepSeconds),
                [&api, strDomain] { api.runMaintenanceDomain(strDomain); },
                [strDomain] { sp::logWarn("maintenance.failed", {{"domain", strDomain}}); });
        }
        maintenance.add(std::chrono::seconds(config.m_nMetricsRefreshSeconds),
            [&api] { api.sampleTemporaryMetrics(); },
            [] { sp::logWarn("metrics.temporary_sample_failed", {}); });

        // 指标刷新是独立线程：维护循环周期是 300s，而 apply_lag、term 这类 gauge 的
        // 告警窗口以分钟计，必须秒级刷新才能反映"正在滞后"而不是"上次维护时的值"。
        // - 只读且幂等，失败只记日志，不影响主循环。
        // - 退出条件与主循环共用 g_bStopping，每 100ms 检查一次。
        std::thread threadMetricsRefresh([&api, &config] {
            while (!g_bStopping.load()) {
                try {
                    api.runMetricsRefresh();
                } catch (const std::exception &errorException) {
                    sp::logWarn("metrics.refresh_failed", {{"error", errorException.what()}});
                }
                for (int nTick = 0;
                     nTick < config.m_nMetricsRefreshSeconds * 10 && !g_bStopping.load();
                     ++nTick) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
        });

        server.run();
        g_bStopping.store(true);
        if (threadStopper.joinable()) {
            // 唤醒停止线程，避免其永久阻塞读（正常路径由信号写入唤醒）。
            if (g_arrSignalFd[1] >= 0) {
                const char cByte = 1;
                const ssize_t nIgnored = ::write(g_arrSignalFd[1], &cByte, 1);
                (void)nIgnored;
            }
            threadStopper.join();
        }
        maintenance.stop();
        if (threadMetricsRefresh.joinable()) {
            threadMetricsRefresh.join();
        }
        sp::logInfo("server.stopped", {});
    } catch (const sp::Error &errorException) {
        sp::logError("server.start_failed",
                     {{"status", errorException.m_nStatus},
                      {"code", errorException.m_strCode},
                      {"message", errorException.what()}});
        sp::logShutdown();
        return 1;
    } catch (const std::exception &errorException) {
        sp::logError("server.start_failed", {{"error", errorException.what()}});
        sp::logShutdown();
        return 1;
    }
    sp::logShutdown();
    return 0;
}
