// src/api 协议翻译层单测（P0-C）：用 FakeEngine 驱动 EngineGateway 的纯翻译逻辑，
// 不启动真实引擎、不依赖 RocksDB / Raft / 网络 / 磁盘。
//
// 覆盖对象是 src/api/gateway.cpp：EngineResult -> HTTP 状态码/正文的对外契约、鉴权翻译、
// 二进制正文契约、Range/ETag 头转发、分页与游标、路径/查询解析，以及 WebAuthBackend 出口。
//
// 关键实测结论（详见测试名与 note 输出）：网关对 EngineResult.m_nStatus 是**逐字透传**
// （identity），唯一例外是 normalizeEngineFailure() 把业务码 node_not_member 统一改写为
// 503 + 契约正文。业务错误码 -> 状态的映射发生在引擎与 common/error.cpp，网关不重映射。
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "api/gateway.h"
#include "api/service.h"
#include "common/auth_types.h"
#include "common/config.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/stream.h"
#include "engine/request_authorization.h"
#include "engine/storage_engine.h"
#include "http/context.h"
#include "http/request.h"
#include "http/response.h"

namespace {

using sp::Json;
using sp::engine::EngineResult;
using sp::engine::PackageQuery;

int g_nFailures = 0;
int g_nChecks = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        ++g_nFailures;
        std::cout << "FAIL  " << strWhat << "\n";
    }
}

// 关键实测量：与判据一起打印，供评审对账时直接引用，不必复跑。
void note(const std::string &strText) { std::cout << "NOTE  " << strText << "\n"; }

// 断言 fn 抛出 sp::Error 且状态码/错误码精确匹配（网关的错误出口契约）。
template <typename Fn>
void checkThrows(Fn fn, int nStatus, const std::string &strCode, const std::string &strWhat) {
    ++g_nChecks;
    try {
        fn();
    } catch (const sp::Error &errThrown) {
        if (errThrown.m_nStatus != nStatus || errThrown.m_strCode != strCode) {
            ++g_nFailures;
            std::cout << "FAIL  " << strWhat << "（得到 " << errThrown.m_nStatus << "/"
                      << errThrown.m_strCode << "，期望 " << nStatus << "/" << strCode << "）\n";
        }
        return;
    } catch (...) {
        ++g_nFailures;
        std::cout << "FAIL  " << strWhat << "（抛出非 sp::Error 异常）\n";
        return;
    }
    ++g_nFailures;
    std::cout << "FAIL  " << strWhat << "（未抛出异常）\n";
}

// handle 的解析失败与引擎失败都经 Response 出口；认证后端仍遵循异常接口。
void checkResponseError(const sp::RequestContext &ctxRequest, int nStatus,
                        const std::string &strCode, const std::string &strWhat) {
    const auto jsBody = sp::parseJsonStrict(ctxRequest.m_resResponse.m_strBody);
    check(ctxRequest.m_resResponse.m_nStatus == nStatus &&
              jsBody.at("error").value("code", "") == strCode, strWhat);
}

// ---- 最小 Fake 引擎 ------------------------------------------------------------------
// 实现 StorageEngine 的全部纯虚接口；每个 EngineResult 方法返回按方法名预设的结果
//（未预设则返回 200 空对象），并把方法名记入调用日志。少数方法额外捕获入参，供断言
// 网关是否正确翻译请求头/查询/请求体。未使用的形参一律省略形参名以规避 -Wunused-parameter。
class FakeEngine final : public sp::engine::StorageEngine {
public:
    void setResult(const std::string &strName, EngineResult result) {
        m_mapResults[strName] = std::move(result);
    }
    void resetCalls() { m_vCalls.clear(); }
    bool called(const std::string &strName) const {
        return std::find(m_vCalls.begin(), m_vCalls.end(), strName) != m_vCalls.end();
    }
    std::string lastCall() const { return m_vCalls.empty() ? std::string() : m_vCalls.back(); }

    // 预设的引擎行为开关。
    bool m_bReady = true;
    bool m_bThrowDatabaseUnavailable = false;
    std::string m_strReadyDetail;
    bool m_bClusterVoter = true;
    // 捕获的翻译入参。
    std::string m_strAuthToken;
    bool m_bAuthRequireWrite = false;
    std::string m_strBlobRange;
    std::string m_strBlobIfNoneMatch;
    std::string m_strBlobIfRange;
    bool m_bBlobHead = false;
    int m_nListVersionsLimit = 0;
    std::string m_strListVersionsCursor;
    bool m_bListVersionsCanWrite = false;
    std::string m_strAiQueueAfter;
    bool m_bAiQueueAllowSync = false;
    // 观测网关是否给当前命令注入了通用 request_authorization。选定项目 + 工作流/
    // 项目权限开启时，commit 会用这个通用授权覆盖 AI 管理命令自带的全局 admin 作用域。
    bool m_bAiAuthScopePresent = false;
    std::string m_strAiAuthScopeProject;
    std::string m_strAiAuthScopePermission;
    // AI 管理命令与 AI 只读入口捕获的翻译入参。
    std::string m_strAiAdminUser;
    std::string m_strAiAdminSession;
    std::string m_strAiAdminProject;
    std::string m_strAiAdminWorker;
    std::string m_strAiAdminIdemKey;
    Json m_jsAiAdminBody;
    uint64_t m_u64AiExpectedRevision = 0;
    bool m_bAiQcActivation = false;
    PackageQuery m_capturedQuery;
    std::string m_strConvState;
    std::string m_strConvPackage;
    int m_nConvLimit = 0;
    std::string m_strConvCursor;
    int m_nAnnLimit = 0;
    std::string m_strAnnCursor;
    int m_nHeartbeatProgress = -1;
    std::string m_strUploadBody;
    std::string m_strCreateUploadFilename;
    std::string m_strCreateUploadedById;
    std::string m_strCreateUploadedByName;
    int m_nListUploadsLimit = 0;
    std::string m_strListUploadsCursor;
    std::string m_strListUploadsState;
    uint64_t m_u64StreamLength = 0;
    std::string m_strStreamBody;
    std::string m_strWebSessionDigest;
    std::string m_strWebSessionProject;
    bool m_bWebSessionTouch = true;
    std::string m_strLoginUser;
    // 标注预览重绑捕获的翻译入参（项目必须来自路径，不能取自会话当前项目）。
    std::string m_strRebindProject;
    Json m_jsRebindBody;
    std::string m_strLoginClient;
    std::string m_strLoginIp;
    int m_nAdminLimit = 0;
    std::string m_strAdminCursor;
    // workflowRequest 捕获的翻译入参（operation / 输入 JSON / 幂等键 / 会话身份）。
    std::string m_strWorkflowOperation;
    Json m_jsWorkflowInput;
    std::string m_strWorkflowIdemKey;
    std::string m_strWorkflowProject;
    std::string m_strWorkflowUser;
    // 主动学习反馈检查捕获的翻译入参。
    std::string m_strActiveLearningProject;
    std::string m_strInspectPackageId;
    int m_nInspectVersion = 0;
    std::string m_strInspectManifestDigest;
    std::string m_strInspectPath;
    std::string m_strInspectSha256;
    // 主动学习人工工作流捕获的翻译入参。
    std::string m_strActiveLearningUser;
    std::string m_strActiveLearningSession;
    std::string m_strActiveLearningOperation;
    Json m_jsActiveLearningInput;
    std::string m_strActiveLearningIdemKey;
    // claimConversion 捕获的能力声明；m_bClaimWithCapabilities 记录走的是否 3 参重载。
    Json m_jsClaimCapabilities;
    bool m_bClaimWithCapabilities = false;
    std::vector<std::string> m_vCalls;

private:
    void captureAiAuthorizationScope() {
        m_bAiAuthScopePresent = sp::engine::s_optRequestAuthorization.has_value();
        if (!m_bAiAuthScopePresent) return;
        m_strAiAuthScopeProject = sp::engine::s_optRequestAuthorization->m_strProject;
        m_strAiAuthScopePermission = sp::engine::s_optRequestAuthorization->m_strPermission;
    }
    void record(const std::string &strName) { m_vCalls.push_back(strName); }
    EngineResult resultFor(const std::string &strName) {
        record(strName);
        if (m_bThrowDatabaseUnavailable) {
            throw sp::Error(503, "database_unavailable", "injected engine failure");
        }
        const auto iterResult = m_mapResults.find(strName);
        return iterResult != m_mapResults.end() ? iterResult->second : m_defaultResult;
    }

    // ---- IEngineLifecycle ----
    bool start() override {
        record("start");
        return true;
    }
    void stop() override { record("stop"); }
    bool ready(std::string &strDetail) override {
        record("ready");
        strDetail = m_strReadyDetail;
        return m_bReady;
    }
    bool isClusterVoter() const override { return m_bClusterVoter; }
    std::string backendName() const override { return "fake"; }
    EngineResult authenticate(const std::string &strToken, bool bRequireWrite) override {
        m_strAuthToken = strToken;
        m_bAuthRequireWrite = bRequireWrite;
        return resultFor("authenticate");
    }
    EngineResult collectMetrics() override { return resultFor("collectMetrics"); }

    EngineResult aiNextQcTask(const std::string &, const std::string &, const std::string &,
                              const std::string &strAfterTaskId,
                              bool bAllowSyncClaims) override {
        m_strAiQueueAfter = strAfterTaskId;
        m_bAiQueueAllowSync = bAllowSyncClaims;
        return resultFor("aiNextQcTask");
    }
    // AI 只读入口：用于验证当前项目与 data.read 初判。
    EngineResult aiCapability(const std::string &strProject) override {
        m_strAiAdminProject = strProject;
        return resultFor("aiCapability");
    }
    EngineResult aiGetTask(const std::string &strProject,
                           const std::string &strTaskId) override {
        m_strAiAdminProject = strProject;
        m_strAiAdminWorker = strTaskId;
        return resultFor("aiGetTask");
    }
    EngineResult aiGetTaskResult(const std::string &strProject,
                                 const std::string &strTaskId) override {
        m_strAiAdminProject = strProject;
        m_strAiAdminWorker = strTaskId;
        return resultFor("aiGetTaskResult");
    }
    // AI 管理命令：命令体自带 request_authorization，网关不得再注入通用授权。
    EngineResult aiOpenAiConfigPut(const std::string &strUser,
                                   const std::string &strSession,
                                   const Json &jsBody,
                                   const std::string &strIdemKey) override {
        captureAiAuthorizationScope();
        m_strAiAdminUser = strUser;
        m_strAiAdminSession = strSession;
        m_jsAiAdminBody = jsBody;
        m_strAiAdminIdemKey = strIdemKey;
        return resultFor("aiOpenAiConfigPut");
    }
    EngineResult aiSetFeatures(const std::string &strUser, const std::string &strSession,
                               const Json &jsBody,
                               const std::string &strIdemKey) override {
        captureAiAuthorizationScope();
        m_strAiAdminUser = strUser;
        m_strAiAdminSession = strSession;
        m_jsAiAdminBody = jsBody;
        m_strAiAdminIdemKey = strIdemKey;
        return resultFor("aiSetFeatures");
    }
    EngineResult aiRegisterWorker(const std::string &strUser,
                                  const std::string &strSession,
                                  const Json &jsBody,
                                  const std::string &strIdemKey) override {
        captureAiAuthorizationScope();
        m_strAiAdminUser = strUser;
        m_strAiAdminSession = strSession;
        m_jsAiAdminBody = jsBody;
        m_strAiAdminIdemKey = strIdemKey;
        return resultFor("aiRegisterWorker");
    }
    EngineResult aiUpdateWorker(const std::string &strUser,
                                const std::string &strSession,
                                const std::string &strWorkerId, const Json &jsBody,
                                const std::string &strIdemKey) override {
        captureAiAuthorizationScope();
        m_strAiAdminUser = strUser;
        m_strAiAdminSession = strSession;
        m_strAiAdminWorker = strWorkerId;
        m_jsAiAdminBody = jsBody;
        m_strAiAdminIdemKey = strIdemKey;
        return resultFor("aiUpdateWorker");
    }
    EngineResult aiProjectActivationPut(const std::string &strUser,
                                        const std::string &strSession,
                                        const std::string &strProjectId,
                                        const Json &jsBody,
                                        const std::string &strIdemKey,
                                        bool bQc) override {
        captureAiAuthorizationScope();
        m_strAiAdminUser = strUser;
        m_strAiAdminSession = strSession;
        m_strAiAdminProject = strProjectId;
        m_jsAiAdminBody = jsBody;
        m_strAiAdminIdemKey = strIdemKey;
        m_bAiQcActivation = bQc;
        return resultFor("aiProjectActivationPut");
    }
    EngineResult aiProjectActivationDisable(const std::string &strUser,
                                            const std::string &strSession,
                                            const std::string &strProjectId,
                                            std::uint64_t u64ExpectedRevision,
                                            const std::string &strIdemKey,
                                            bool bQc) override {
        captureAiAuthorizationScope();
        m_strAiAdminUser = strUser;
        m_strAiAdminSession = strSession;
        m_strAiAdminProject = strProjectId;
        m_u64AiExpectedRevision = u64ExpectedRevision;
        m_strAiAdminIdemKey = strIdemKey;
        m_bAiQcActivation = bQc;
        return resultFor("aiProjectActivationDisable");
    }
    EngineResult aiWorkerCredentialIssue(const std::string &strUser,
                                         const std::string &strSession,
                                         const std::string &strWorkerId,
                                         const Json &jsBody,
                                         const std::string &strIdemKey) override {
        captureAiAuthorizationScope();
        m_strAiAdminUser = strUser;
        m_strAiAdminSession = strSession;
        m_strAiAdminWorker = strWorkerId;
        m_jsAiAdminBody = jsBody;
        m_strAiAdminIdemKey = strIdemKey;
        return resultFor("aiWorkerCredentialIssue");
    }
    EngineResult aiWorkerCredentialRevoke(const std::string &strUser,
                                          const std::string &strSession,
                                          const std::string &strWorkerId,
                                          const Json &jsBody,
                                          const std::string &strIdemKey) override {
        captureAiAuthorizationScope();
        m_strAiAdminUser = strUser;
        m_strAiAdminSession = strSession;
        m_strAiAdminWorker = strWorkerId;
        m_jsAiAdminBody = jsBody;
        m_strAiAdminIdemKey = strIdemKey;
        return resultFor("aiWorkerCredentialRevoke");
    }
    int recoverExpiredLeases(int) override { return 0; }
    int purgeDeletedVersions(int) override { return 0; }
    int reclaimOrphans(int) override { return 0; }
    int sweepLoginAttempts(int) override { return 0; }
    int sweepIdempotency(int) override { return 0; }
    int sweepWebSessions(int) override { return 0; }
    int reclaimAdminOpRecords(int) override { return 0; }
    int pruneAdminAuditRecords(int) override { return 0; }
    int repairMissingReplicas(int) override { return 0; }
    int auditChunkRefs(int) override { return 0; }
    bool maybeSnapshot() override { return false; }
    void recoverAssembling(int) override { record("recoverAssembling"); }
    void expireStaleUploads(int) override { record("expireStaleUploads"); }
    void cleanupTemporaryDirs(int) override { record("cleanupTemporaryDirs"); }

    // ---- IObjectStore ----
    EngineResult createUpload(const std::string &, uint64_t, const std::string &,
                              const std::string &strFilename, const std::string &strUploadedById,
                              const std::string &strUploadedByName,
                              const std::string &) override {
        m_strCreateUploadFilename = strFilename;
        m_strCreateUploadedById = strUploadedById;
        m_strCreateUploadedByName = strUploadedByName;
        return resultFor("createUpload");
    }
    EngineResult deleteUpload(const std::string &, const std::string &) override {
        return resultFor("deleteUpload");
    }
    EngineResult getUpload(const std::string &, const std::string &) override {
        return resultFor("getUpload");
    }
    EngineResult listUploads(const std::string &, int nLimit, const std::string &strCursor,
                             const std::string &strState) override {
        m_nListUploadsLimit = nLimit;
        m_strListUploadsCursor = strCursor;
        m_strListUploadsState = strState;
        return resultFor("listUploads");
    }
    EngineResult putPart(const std::string &, const std::string &, int, const char *pData,
                         uint64_t u64Length, const std::string &) override {
        m_strUploadBody.assign(pData, static_cast<size_t>(u64Length));
        return resultFor("putPart");
    }
    EngineResult putPartStream(const std::string &, const std::string &, int, uint64_t u64Length,
                               const std::function<size_t(char *, size_t)> &fnRead,
                               const std::string &) override {
        m_u64StreamLength = u64Length;
        std::string strBuffer(static_cast<size_t>(u64Length), '\0');
        const size_t nRead = u64Length == 0 ? 0 : fnRead(strBuffer.data(),
                                                          static_cast<size_t>(u64Length));
        strBuffer.resize(nRead);
        m_strStreamBody = strBuffer;
        return resultFor("putPartStream");
    }
    EngineResult completeUpload(const std::string &, const std::string &) override {
        return resultFor("completeUpload");
    }
    EngineResult readBlob(const std::string &, const std::string &, const std::string &strRange,
                          const std::string &strIfNoneMatch, const std::string &strIfRange,
                          bool bHead) override {
        m_strBlobRange = strRange;
        m_strBlobIfNoneMatch = strIfNoneMatch;
        m_strBlobIfRange = strIfRange;
        m_bBlobHead = bHead;
        return resultFor("readBlob");
    }

    // ---- IPackageStore ----
    EngineResult createPackage(const std::string &, const std::string &) override {
        return resultFor("createPackage");
    }
    EngineResult createVersion(const std::string &, const std::string &, const std::string &, int,
                               const std::optional<Json> &, const std::string &) override {
        return resultFor("createVersion");
    }
    EngineResult setManifest(const std::string &, const std::string &, int, const Json &) override {
        return resultFor("setManifest");
    }
    EngineResult publishVersion(const std::string &, const std::string &, int, const std::string &,
                                const std::string &) override {
        return resultFor("publishVersion");
    }
    EngineResult getVersion(const std::string &, const std::string &, int) override {
        return resultFor("getVersion");
    }
    EngineResult listVersions(const std::string &, const std::string &, int nLimit,
                              const std::string &strCursor, bool bCanWrite) override {
        m_nListVersionsLimit = nLimit;
        m_strListVersionsCursor = strCursor;
        m_bListVersionsCanWrite = bCanWrite;
        return resultFor("listVersions");
    }
    EngineResult deleteVersion(const std::string &, const std::string &, int) override {
        return resultFor("deleteVersion");
    }
    EngineResult activeLearningCapability(const std::string &strProject) override {
        m_strActiveLearningProject = strProject;
        return resultFor("activeLearningCapability");
    }
    EngineResult inspectActiveLearningFeedback(const std::string &strProject,
                                               const std::string &strPackageId, int nVersion,
                                               const std::string &strManifestDigest,
                                               const std::string &strPath,
                                               const std::string &strSha256) override {
        m_strActiveLearningProject = strProject;
        m_strInspectPackageId = strPackageId;
        m_nInspectVersion = nVersion;
        m_strInspectManifestDigest = strManifestDigest;
        m_strInspectPath = strPath;
        m_strInspectSha256 = strSha256;
        return resultFor("inspectActiveLearningFeedback");
    }
    EngineResult activeLearningRequest(const std::string &strProject,
                                      const std::string &strUser,
                                      const std::string &strSessionDigest,
                                      const std::string &strOperation, const Json &jsInput,
                                      const std::string &strIdemKey) override {
        m_strActiveLearningProject = strProject;
        m_strActiveLearningUser = strUser;
        m_strActiveLearningSession = strSessionDigest;
        m_strActiveLearningOperation = strOperation;
        m_jsActiveLearningInput = jsInput;
        m_strActiveLearningIdemKey = strIdemKey;
        return resultFor("activeLearning:" + strOperation);
    }
    EngineResult listPackages(const std::string &, const PackageQuery &query) override {
        m_capturedQuery = query;
        return resultFor("listPackages");
    }
    EngineResult createConversion(const std::string &, const std::string &, const std::string &, int,
                                  const std::string &, const Json &) override {
        return resultFor("createConversion");
    }
    EngineResult listConversions(const std::string &, const std::string &strState,
                                 const std::string &strPackage, int nLimit,
                                 const std::string &strCursor) override {
        m_strConvState = strState;
        m_strConvPackage = strPackage;
        m_nConvLimit = nLimit;
        m_strConvCursor = strCursor;
        return resultFor("listConversions");
    }
    EngineResult getConversion(const std::string &, const std::string &) override {
        return resultFor("getConversion");
    }
    EngineResult cancelConversion(const std::string &, const std::string &) override {
        return resultFor("cancelConversion");
    }
    EngineResult claimConversion(const std::string &, const std::string &) override {
        return resultFor("claimConversion");
    }
    EngineResult claimConversion(const std::string &, const std::string &,
                                 const Json &jsCapabilities) override {
        m_jsClaimCapabilities = jsCapabilities;
        m_bClaimWithCapabilities = true;
        return resultFor("claimConversion");
    }
    EngineResult heartbeatConversion(const std::string &, const std::string &, const std::string &,
                                     int nProgress) override {
        m_nHeartbeatProgress = nProgress;
        return resultFor("heartbeatConversion");
    }
    EngineResult completeConversion(const std::string &, const std::string &, const std::string &,
                                    const std::string &, int, const std::string &) override {
        return resultFor("completeConversion");
    }
    EngineResult failConversion(const std::string &, const std::string &, const std::string &,
                                const std::string &) override {
        return resultFor("failConversion");
    }

    // ---- 质量工作流 / 训练交付（IEngineWorkflow，经 workflowRequest 单入口）----
    EngineResult workflowRequest(const std::string &strProject, const std::string &strUser,
                                 const std::string &, const std::string &strOperation,
                                 const Json &jsInput, const std::string &strIdemKey) override {
        m_strWorkflowProject = strProject;
        m_strWorkflowUser = strUser;
        m_strWorkflowOperation = strOperation;
        m_jsWorkflowInput = jsInput;
        m_strWorkflowIdemKey = strIdemKey;
        return resultFor("workflow:" + strOperation);
    }

    // ---- IAnnotationStore ----
    EngineResult annotationCapability(const std::string &, const std::string &, int, bool) override {
        return resultFor("annotationCapability");
    }
    EngineResult annotationPreviewSummary(const std::string &, const std::string &, int) override {
        return resultFor("annotationPreviewSummary");
    }
    EngineResult annotationPreviewEpisode(const std::string &, const std::string &, int,
                                          uint64_t) override {
        return resultFor("annotationPreviewEpisode");
    }
    EngineResult annotationPrepare(const std::string &, const std::string &, int,
                                   const std::string &) override {
        return resultFor("annotationPrepare");
    }
    EngineResult annotationGetLabels(const std::string &) override {
        return resultFor("annotationGetLabels");
    }
    EngineResult annotationPutLabels(const std::string &, uint64_t, const Json &) override {
        return resultFor("annotationPutLabels");
    }
    EngineResult annotationGetEpisode(const std::string &, const std::string &, int,
                                      uint64_t) override {
        return resultFor("annotationGetEpisode");
    }
    EngineResult annotationClaim(const std::string &, const std::string &, uint64_t,
                                 const std::string &) override {
        return resultFor("annotationClaim");
    }
    EngineResult annotationRenew(const std::string &, const std::string &, uint64_t,
                                 const std::string &) override {
        return resultFor("annotationRenew");
    }
    EngineResult annotationRelease(const std::string &, const std::string &, uint64_t,
                                   const std::string &) override {
        return resultFor("annotationRelease");
    }
    EngineResult annotationSaveDraft(const std::string &, const std::string &, uint64_t,
                                     const std::string &, uint64_t, const Json &,
                                     const Json &) override {
        return resultFor("annotationSaveDraft");
    }
    EngineResult annotationSubmit(const std::string &, const std::string &, uint64_t,
                                  const std::string &, uint64_t, uint64_t, const std::string &,
                                  const Json &, const std::string &, const Json &) override {
        return resultFor("annotationSubmit");
    }
    EngineResult annotationPutReview(const std::string &, const std::string &, uint64_t,
                                     const std::string &, const Json &, const std::string &,
                                     const std::string &) override {
        return resultFor("annotationPutReview");
    }
    EngineResult annotationListEpisodes(const std::string &, const std::string &, int nLimit,
                                        const std::string &strCursor) override {
        m_nAnnLimit = nLimit;
        m_strAnnCursor = strCursor;
        return resultFor("annotationListEpisodes");
    }
    EngineResult annotationListReviews(const std::string &, const std::string &, uint64_t, int,
                                       const std::string &) override {
        return resultFor("annotationListReviews");
    }
    EngineResult annotationReadPreview(const std::string &, const std::string &, int, uint64_t,
                                       const std::string &, const std::string &strRange,
                                       const std::string &strIfNoneMatch,
                                       const std::string &strIfRange, bool bHead) override {
        m_strBlobRange = strRange;
        m_strBlobIfNoneMatch = strIfNoneMatch;
        m_strBlobIfRange = strIfRange;
        m_bBlobHead = bHead;
        return resultFor("annotationReadPreview");
    }
    EngineResult annotationRebindPreview(const std::string &strProject,
                                         const Json &jsBody) override {
        captureAiAuthorizationScope();
        m_strRebindProject = strProject;
        m_jsRebindBody = jsBody;
        return resultFor("annotationRebindPreview");
    }

    // ---- IAdminStore ----
    EngineResult webLogin(const std::string &strUsername, const std::string &,
                          const std::string &strClient, const std::string &strClientIp) override {
        m_strLoginUser = strUsername;
        m_strLoginClient = strClient;
        m_strLoginIp = strClientIp;
        return resultFor("webLogin");
    }
    EngineResult webSession(const std::string &strSessionDigest,
                            const std::string &strProjectId, bool bTouch) override {
        m_strWebSessionDigest = strSessionDigest;
        m_strWebSessionProject = strProjectId;
        m_bWebSessionTouch = bTouch;
        return resultFor("webSession");
    }
    EngineResult webSelectProject(const std::string &, const std::string &) override {
        return resultFor("webSelectProject");
    }
    EngineResult webRenewCsrf(const std::string &, const std::string &) override {
        return resultFor("webRenewCsrf");
    }
    EngineResult webLogout(const std::string &) override { return resultFor("webLogout"); }
    EngineResult adminListProjects(int nLimit, const std::string &strCursor) override {
        m_nAdminLimit = nLimit;
        m_strAdminCursor = strCursor;
        return resultFor("adminListProjects");
    }
    EngineResult adminCreateProject(const std::string &, const std::string &, const std::string &,
                                    const std::string &, const std::string &) override {
        return resultFor("adminCreateProject");
    }
    EngineResult adminListTokens(const std::string &, int, const std::string &) override {
        return resultFor("adminListTokens");
    }
    EngineResult adminIssueToken(const std::string &, const std::string &, const std::string &,
                                 const std::string &, bool, const std::string &) override {
        return resultFor("adminIssueToken");
    }
    EngineResult adminRevokeToken(const std::string &, const std::string &, const std::string &,
                                  const std::string &) override {
        return resultFor("adminRevokeToken");
    }
    EngineResult adminRevokeAllTokens(const std::string &, const std::string &,
                                      const std::string &, const std::string &) override {
        return resultFor("adminRevokeAllTokens");
    }
    EngineResult adminListUsers(int, const std::string &) override {
        return resultFor("adminListUsers");
    }
    EngineResult adminCreateUser(const std::string &, const std::string &, const std::string &,
                                 const std::string &, const std::string &, const std::string &,
                                 bool) override {
        return resultFor("adminCreateUser");
    }
    EngineResult adminSetUserDisabled(const std::string &, const std::string &,
                                      const std::string &, const std::string &, bool) override {
        return resultFor("adminSetUserDisabled");
    }
    EngineResult adminSetUserProject(const std::string &, const std::string &, const std::string &,
                                     const std::string &, const std::string &, bool) override {
        return resultFor("adminSetUserProject");
    }
    EngineResult adminRevokeUserProject(const std::string &, const std::string &,
                                        const std::string &, const std::string &,
                                        const std::string &) override {
        return resultFor("adminRevokeUserProject");
    }
    EngineResult adminRevokeUserSessions(const std::string &, const std::string &,
                                         const std::string &, const std::string &) override {
        return resultFor("adminRevokeUserSessions");
    }
    EngineResult adminFeatureFlags() override { return resultFor("adminFeatureFlags"); }
    EngineResult adminEnableSafeBlobGc(const std::string &, const std::string &,
                                       const std::string &) override {
        return resultFor("adminEnableSafeBlobGc");
    }
    EngineResult adminEnableChunkRefIndex(const std::string &, const std::string &,
                                          const std::string &) override {
        return resultFor("adminEnableChunkRefIndex");
    }
    EngineResult adminEnableConversionCancelResolution(const std::string &, const std::string &,
                                                       const std::string &) override {
        return resultFor("adminEnableConversionCancelResolution");
    }
    EngineResult adminEnableAdminResultV1(const std::string &, const std::string &,
                                          const std::string &) override {
        return resultFor("adminEnableAdminResultV1");
    }
    EngineResult adminEnableResumableUploadAssembly(const std::string &, const std::string &,
                                                    const std::string &) override {
        return resultFor("adminEnableResumableUploadAssembly");
    }
    EngineResult adminEnableCredentialOrderV1(const std::string &, const std::string &,
                                              const std::string &) override {
        return resultFor("adminEnableCredentialOrderV1");
    }

    std::map<std::string, EngineResult> m_mapResults;
    EngineResult m_defaultResult{200, Json::object()};
};

// FakeEngine 通过公开构造直接注入。

// 顺序读取的请求体（流式上传路径用）。
class TestBodyReader final : public sp::BodyReader {
public:
    explicit TestBodyReader(std::string strData) : m_strData(std::move(strData)) {}
    size_t read(char *pBuffer, size_t nSize) override {
        if (m_nPos >= m_strData.size()) {
            return 0;
        }
        const size_t nCopy = std::min(nSize, m_strData.size() - m_nPos);
        std::memcpy(pBuffer, m_strData.data() + m_nPos, nCopy);
        m_nPos += nCopy;
        return nCopy;
    }
    uint64_t remaining() const override {
        return static_cast<uint64_t>(m_strData.size() - m_nPos);
    }

private:
    std::string m_strData;
    size_t m_nPos = 0;
};

// 分块流式正文（blob chunked 路径用）。
class TestChunkedBody final : public sp::ChunkedBody {
public:
    explicit TestChunkedBody(std::string strData) : m_strData(std::move(strData)) {}
    bool readRange(uint64_t u64Offset, uint64_t u64Length, std::string &strOut) override {
        if (u64Offset >= m_strData.size()) {
            strOut.clear();
            return true;
        }
        const uint64_t u64End = std::min<uint64_t>(m_strData.size(), u64Offset + u64Length);
        strOut = m_strData.substr(static_cast<size_t>(u64Offset),
                                  static_cast<size_t>(u64End - u64Offset));
        return true;
    }

private:
    std::string m_strData;
};

struct Harness {
    Harness() {
        auto upFake = std::make_unique<FakeEngine>();
        m_pFake = upFake.get();
        m_upGateway = std::make_unique<sp::EngineGateway>(m_config, std::move(upFake));
    }
    sp::Config m_config;
    FakeEngine *m_pFake = nullptr;
    std::unique_ptr<sp::EngineGateway> m_upGateway;
};

// ---- 上下文构造辅助 ----
sp::RequestContext makeCtx(const std::string &strMethod, const std::string &strRoute) {
    sp::RequestContext ctxRequest;
    ctxRequest.m_request.m_strMethod = strMethod;
    ctxRequest.m_strRouteName = strRoute;
    ctxRequest.m_strProjectId = "proj1";
    return ctxRequest;
}
void setParam(sp::RequestContext &ctxRequest, const std::string &strKey,
              const std::string &strValue) {
    ctxRequest.m_mapPathParams[strKey] = strValue;
}
void setQuery(sp::RequestContext &ctxRequest, const std::string &strQuery) {
    ctxRequest.m_request.m_strQuery = strQuery;
}
// 请求头名必须小写：HttpRequest::findHeader 把查询名转小写后与存储键比较。
void setHeader(sp::RequestContext &ctxRequest, const std::string &strName,
               const std::string &strValue) {
    ctxRequest.m_request.m_vHeaders.emplace_back(strName, strValue);
}
void setBody(sp::RequestContext &ctxRequest, const std::string &strBody) {
    ctxRequest.m_strBody = strBody;
}

const std::string kSha64(64, 'a');   // 64 位十六进制占位（sha256 / manifest_digest）
const std::string kId32(32, 'b');    // 32 位十六进制占位（package_id / project_id）

EngineResult errResult(int nStatus, const std::string &strCode, const std::string &strMessage) {
    return EngineResult{nStatus, Json{{"error", {{"code", strCode}, {"message", strMessage}}}}};
}

// ---- 1. EngineResult -> HTTP 状态码映射（透传全表）----
void testStatusCodeMappingTable() {
    // 实测：respond() 用 m_nStatus = result.m_nStatus 逐字透传，不查错误码重映射。
    // 因此对每个业务错误码，喂给引擎一个 {status, error.code} 结果，断言响应状态原样透传、
    // 错误体 code/message 稳定 round-trip。node_not_member 是唯一例外，单列一个用例。
    const std::vector<std::pair<int, std::string>> vTable = {
        {400, "invalid_request"},   {401, "unauthorized"},      {401, "invalid_credentials"},
        {401, "session_expired"},   {401, "auth_ambiguous"},    {401, "legacy_token_disabled"},
        {403, "forbidden"},         {403, "project_required"},  {403, "csrf_failed"},
        {404, "not_found"},         {409, "part_conflict"},     {409, "version_conflict"},
        {409, "idempotency_conflict"}, {409, "invalid_state"},  {409, "username_exists"},
        {409, "label_conflict"},    {409, "lease_conflict"},    {409, "draft_conflict"},
        {409, "episode_conflict"},  {410, "upload_expired"},    {410, "version_deleted"},
        {410, "blob_deleted"},      {413, "request_too_large"}, {416, "range_not_satisfiable"},
        {422, "checksum_mismatch"}, {422, "invalid_manifest"},  {422, "invalid_annotation"},
        {429, "concurrency_limit"}, {429, "rate_limited"},      {500, "internal_error"},
        {503, "database_unavailable"}, {503, "blob_unavailable"}, {503, "queue_full"},
        {503, "service_unavailable"}, {507, "insufficient_storage"},
    };
    for (const auto &[nStatus, strCode] : vTable) {
        Harness harness;
        harness.m_pFake->setResult("getUpload", errResult(nStatus, strCode, "消息-" + strCode));
        auto ctxRequest = makeCtx("GET", "GET /v1/uploads/{id}");
        setParam(ctxRequest, "id", "up1");
        harness.m_upGateway->handle(ctxRequest);
        const sp::Response &resOut = ctxRequest.m_resResponse;
        check(resOut.m_nStatus == nStatus, "透传状态码 " + std::to_string(nStatus) + "/" + strCode);
        const Json jsOut = sp::parseJsonStrict(resOut.m_strBody);
        check(jsOut.contains("error") && jsOut["error"].value("code", "") == strCode,
              "错误体 code 稳定 round-trip: " + strCode);
        check(jsOut["error"].value("message", "") == "消息-" + strCode,
              "错误体 message 稳定 round-trip: " + strCode);
        check(resOut.headerOr("Content-Type").find("application/json") != std::string::npos,
              "错误响应 Content-Type 为 JSON: " + strCode);
    }
    note("网关对 EngineResult.m_nStatus 逐字透传（identity），共验证 " +
         std::to_string(vTable.size()) + " 个业务错误码；唯一重映射是 node_not_member->503");

    // 成功路径 200/201/204：状态透传，正文非 error。
    for (const int nStatus : {200, 201, 204}) {
        Harness harness;
        harness.m_pFake->setResult("getUpload", EngineResult{nStatus, Json{{"ok", true}}});
        auto ctxRequest = makeCtx("GET", "GET /v1/uploads/{id}");
        setParam(ctxRequest, "id", "up1");
        harness.m_upGateway->handle(ctxRequest);
        check(ctxRequest.m_resResponse.m_nStatus == nStatus,
              "成功状态码透传 " + std::to_string(nStatus));
    }
}

void testFailureCounters() {
    const auto fnCounter = [](const std::string &strName) -> int64_t {
        const std::string strMetrics = sp::Metrics::instance().render();
        const std::string strPrefix = "\n" + strName + " ";
        const size_t nOffset = strMetrics.find(strPrefix);
        return nOffset == std::string::npos ? 0
            : std::stoll(strMetrics.substr(nOffset + strPrefix.size()));
    };
    for (const bool bThrow : {false, true}) {
        Harness harness;
        harness.m_pFake->m_bThrowDatabaseUnavailable = bThrow;
        harness.m_pFake->setResult("getUpload", errResult(503, "database_unavailable", "no quorum"));
        const int64_t i64Before = fnCounter("sp_db_unavailable_total");
        auto ctxRequest = makeCtx("GET", "GET /v1/uploads/{id}");
        setParam(ctxRequest, "id", "up-counter");
        harness.m_upGateway->handle(ctxRequest);
        check(ctxRequest.m_resResponse.m_nStatus == 503 &&
                  fnCounter("sp_db_unavailable_total") == i64Before + 1,
              bThrow ? "DB 异常出口只计一次" : "DB 直接返回出口不漏计");
    }
    Harness harness;
    harness.m_pFake->setResult("getUpload", errResult(507, "insufficient_storage", "capacity"));
    const int64_t i64Before = fnCounter("sp_write_rejected_capacity_total");
    auto ctxRequest = makeCtx("GET", "GET /v1/uploads/{id}");
    setParam(ctxRequest, "id", "up-capacity");
    harness.m_upGateway->handle(ctxRequest);
    check(fnCounter("sp_write_rejected_capacity_total") == i64Before + 1,
          "容量直接返回出口不漏计");
}

// ---- node_not_member -> 503 规范化（经 respond 出口）----
void testNodeNotMemberNormalization() {
    // 409 形状的 node_not_member 必须被改写为 503 + 契约固定正文（历史缺陷回归点）。
    Harness harness409;
    harness409.m_pFake->setResult(
        "getUpload", errResult(409, "node_not_member", "本节点已不在集群投票集中，拒绝写入"));
    auto ctx409 = makeCtx("GET", "GET /v1/uploads/{id}");
    setParam(ctx409, "id", "up1");
    harness409.m_upGateway->handle(ctx409);
    check(ctx409.m_resResponse.m_nStatus == 503, "node_not_member(409 形状) 经 respond 映射为 503");
    const Json jsCanonical = sp::parseJsonStrict(
        R"({"error":{"code":"node_not_member","message":")" +
        std::string(sp::kNodeNotMemberMessage) + R"("}})");
    check(sp::parseJsonStrict(ctx409.m_resResponse.m_strBody) == jsCanonical,
          "node_not_member 响应体为契约固定形状");

    // 503 形状 + 不同措辞：同样改写为固定正文（措辞由网关统一）。
    Harness harness503;
    harness503.m_pFake->setResult("getUpload",
                                  errResult(503, "node_not_member", "引擎侧另一种措辞"));
    auto ctx503 = makeCtx("GET", "GET /v1/uploads/{id}");
    setParam(ctx503, "id", "up1");
    harness503.m_upGateway->handle(ctx503);
    check(ctx503.m_resResponse.m_nStatus == 503, "node_not_member(503 形状) 仍是 503");
    check(sp::parseJsonStrict(ctx503.m_resResponse.m_strBody) == jsCanonical,
          "node_not_member 措辞被统一为契约正文");

    // 其它 503 码（database_unavailable）不被误改写为 node_not_member 正文。
    Harness harnessDb;
    harnessDb.m_pFake->setResult("getUpload", errResult(503, "database_unavailable", "写入未达多数派"));
    auto ctxDb = makeCtx("GET", "GET /v1/uploads/{id}");
    setParam(ctxDb, "id", "up1");
    harnessDb.m_upGateway->handle(ctxDb);
    check(sp::parseJsonStrict(ctxDb.m_resResponse.m_strBody)["error"].value("code", "") ==
              "database_unavailable",
          "非 node_not_member 的 503 正文不被改写");
}

// ---- 2. 鉴权路径 ----
void testAuthenticate() {
    // 令牌缺失 -> 401 unauthorized。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/packages");
        checkThrows([&] { harness.m_upGateway->authenticate(ctxRequest, false); }, 401,
                    "unauthorized", "缺少 Authorization 头 -> 401");
    }
    // 非 Bearer 方案 -> 401 unauthorized。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/packages");
        setHeader(ctxRequest, "authorization", "Basic abc123");
        checkThrows([&] { harness.m_upGateway->authenticate(ctxRequest, false); }, 401,
                    "unauthorized", "非 Bearer 方案 -> 401");
    }
    // 仅前缀 "Bearer "（无令牌）-> 401（size <= prefix）。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/packages");
        setHeader(ctxRequest, "authorization", "Bearer ");
        checkThrows([&] { harness.m_upGateway->authenticate(ctxRequest, false); }, 401,
                    "unauthorized", "空 Bearer 令牌 -> 401");
    }
    // 令牌格式非法（非小写十六进制）-> 401 unauthorized。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/packages");
        setHeader(ctxRequest, "authorization", "Bearer ZZZZ-not-hex");
        checkThrows([&] { harness.m_upGateway->authenticate(ctxRequest, false); }, 401,
                    "unauthorized", "非十六进制令牌 -> 401");
    }
    // 引擎鉴权失败（读令牌访问写资源）-> 透传 403 forbidden，并校验 requireWrite 入参翻译。
    {
        Harness harness;
        harness.m_pFake->setResult("authenticate", errResult(403, "forbidden", "令牌无写权限"));
        auto ctxRequest = makeCtx("PUT", "PUT /v1/x");
        setHeader(ctxRequest, "authorization", "Bearer 0123abcd");
        checkThrows([&] { harness.m_upGateway->authenticate(ctxRequest, true); }, 403, "forbidden",
                    "写权限不足 -> 403 forbidden");
        check(harness.m_pFake->m_strAuthToken == "0123abcd", "剥离 Bearer 前缀后的裸令牌传入引擎");
        check(harness.m_pFake->m_bAuthRequireWrite, "requireWrite=true 正确透传给引擎");
    }
    // 引擎鉴权失败（令牌无效）-> 401 invalid_credentials；requireWrite=false 透传。
    {
        Harness harness;
        harness.m_pFake->setResult("authenticate", errResult(401, "invalid_credentials", "令牌无效"));
        auto ctxRequest = makeCtx("GET", "GET /v1/packages");
        setHeader(ctxRequest, "authorization", "Bearer deadbeef");
        checkThrows([&] { harness.m_upGateway->authenticate(ctxRequest, false); }, 401,
                    "invalid_credentials", "令牌无效 -> 401 invalid_credentials");
        check(!harness.m_pFake->m_bAuthRequireWrite, "requireWrite=false 正确透传给引擎");
    }
    // 被移除节点：引擎 409 node_not_member -> 规范化 503（鉴权是每请求第一道出口）。
    {
        Harness harness;
        harness.m_pFake->setResult("authenticate", errResult(409, "node_not_member", "x"));
        auto ctxRequest = makeCtx("GET", "GET /v1/packages");
        setHeader(ctxRequest, "authorization", "Bearer cafe");
        checkThrows([&] { harness.m_upGateway->authenticate(ctxRequest, false); }, 503,
                    "node_not_member", "鉴权阶段 node_not_member -> 503");
    }
    // 成功：填充审计上下文（项目 / 写权限 / 指纹）。
    {
        Harness harness;
        harness.m_pFake->setResult(
            "authenticate",
            EngineResult{200, Json{{"project_id", "p9"},
                                   {"can_write", true},
                                   {"token_fingerprint", "fp123"}}});
        auto ctxRequest = makeCtx("GET", "GET /v1/packages");
        setHeader(ctxRequest, "authorization", "Bearer 0f1e2d");
        harness.m_upGateway->authenticate(ctxRequest, false);
        check(ctxRequest.m_strProjectId == "p9", "鉴权成功填充 project_id");
        check(ctxRequest.m_bCanWrite, "鉴权成功填充 can_write");
        check(ctxRequest.m_strTokenFingerprint == "fp123", "鉴权成功填充 token_fingerprint");
    }
}

// ---- requireAdminSession 初判（纯函数）----
void testRequireAdminSession() {
    {
        auto ctxRequest = makeCtx("GET", "GET /v1/admin/projects");
        ctxRequest.m_bWebSession = false;
        checkThrows([&] { sp::requireAdminSession(ctxRequest); }, 401, "unauthorized",
                    "无用户会话 -> 401");
    }
    {
        auto ctxRequest = makeCtx("GET", "GET /v1/admin/projects");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = false;
        checkThrows([&] { sp::requireAdminSession(ctxRequest); }, 403, "forbidden",
                    "非管理员会话 -> 403");
    }
    {
        auto ctxRequest = makeCtx("GET", "GET /v1/admin/projects");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        bool bThrew = false;
        try {
            sp::requireAdminSession(ctxRequest);
        } catch (...) {
            bThrew = true;
        }
        check(!bThrew, "管理员会话 -> 通过初判");
    }
}

// ---- 3. 二进制正文契约 ----
void testBinaryBodyContract() {
    // blob 正文必须经 m_optBody 返回；含 CRLF 的二进制正文不得进入响应头（否则撕裂报文）。
    const std::string strBinary = std::string("BIN\x00\x01", 6) + "\r\nX-Injected: evil\r\n" +
                                  std::string("\xff\xfe", 2);
    Harness harness;
    EngineResult resBlob{200, Json::object()};
    resBlob.m_optBody = strBinary;
    resBlob.m_vHeaders = {{"ETag", "\"abc\""}, {"Accept-Ranges", "bytes"}};
    harness.m_pFake->setResult("readBlob", resBlob);
    auto ctxRequest = makeCtx("GET", "GET /v1/blobs/{id}");
    setParam(ctxRequest, "id", "blob1");
    harness.m_upGateway->handle(ctxRequest);

    const sp::Response &resOut = ctxRequest.m_resResponse;
    check(resOut.m_strBody == strBinary, "二进制正文经 m_optBody 逐字节写出（含 NUL/CRLF/高位字节）");
    check(resOut.headerOr("Content-Type") == "application/octet-stream",
          "blob 响应 Content-Type 为 octet-stream");
    // 断言没有任何响应头值包含 CR/LF 或二进制正文（正文未泄漏进头部）。
    bool bHeaderClean = true;
    for (const auto &[strName, strValue] : resOut.m_vHeaders) {
        if (strValue.find('\r') != std::string::npos || strValue.find('\n') != std::string::npos ||
            strValue == strBinary) {
            bHeaderClean = false;
        }
    }
    check(bHeaderClean, "含 CRLF 的二进制正文不出现在任何响应头（不撕裂报文）");
    check(resOut.headerOr("ETag") == "\"abc\"", "引擎附加响应头 ETag 被复制");
    check(resOut.headerOr("Accept-Ranges") == "bytes", "引擎附加响应头 Accept-Ranges 被复制");
}

// ---- HEAD：真实 Content-Length 且流式长度透传 ----
void testHeadAndChunkedLength() {
    // HEAD blob：bHead 翻译为 true，m_bHeadOnly 与真实长度透传（SDK 据此校验下载）。
    Harness harness;
    EngineResult resHead{200, Json::object()};
    resHead.m_optBody = std::string(1234, 'z');  // HEAD 也带完整正文以反映真实长度
    resHead.m_bHeadOnly = true;
    resHead.m_optChunkedLength = 1234ULL;
    harness.m_pFake->setResult("readBlob", resHead);
    auto ctxRequest = makeCtx("HEAD", "HEAD /v1/blobs/{id}");
    setParam(ctxRequest, "id", "blob1");
    harness.m_upGateway->handle(ctxRequest);
    check(harness.m_pFake->m_bBlobHead, "HEAD 请求翻译为 bHead=true 传入引擎");
    check(ctxRequest.m_resResponse.m_bHeadOnly, "响应标记 head-only（接入层不发正文）");
    check(ctxRequest.m_resResponse.m_optChunkedLength.has_value() &&
              *ctxRequest.m_resResponse.m_optChunkedLength == 1234ULL,
          "HEAD 响应携带真实 Content-Length");
    check(ctxRequest.m_resResponse.m_strBody.size() == 1234, "HEAD 正文长度反映资源真实大小");

    // 流式正文（m_spChunked）分支：Content-Type octet-stream + chunked 长度透传。
    Harness harnessChunked;
    EngineResult resChunked{200, Json::object()};
    resChunked.m_spChunked = std::make_shared<TestChunkedBody>("0123456789");
    resChunked.m_optChunkedLength = 10ULL;
    harnessChunked.m_pFake->setResult("readBlob", resChunked);
    auto ctxChunked = makeCtx("GET", "GET /v1/blobs/{id}");
    setParam(ctxChunked, "id", "blob2");
    harnessChunked.m_upGateway->handle(ctxChunked);
    check(ctxChunked.m_resResponse.m_spChunked != nullptr, "流式正文指针被透传到响应");
    check(ctxChunked.m_resResponse.headerOr("Content-Type") == "application/octet-stream",
          "流式正文 Content-Type 为 octet-stream");
    check(ctxChunked.m_resResponse.m_optChunkedLength.has_value() &&
              *ctxChunked.m_resResponse.m_optChunkedLength == 10ULL,
          "流式正文长度透传用于 Content-Length");
}

// ---- 4. Range / ETag / 条件请求翻译 ----
void testRangeEtagTranslation() {
    // 网关职责：把 Range / If-None-Match / If-Range 请求头**原样转发**给引擎，
    // 并把引擎给出的 206/304/416 状态与 Content-Range 头透传回响应。
    // （真正的区间/ETag 判定在 common/range.cpp planBlobResponse，属引擎侧。）
    Harness harness;
    EngineResult resPartial{206, Json::object()};
    resPartial.m_optBody = "01234";
    resPartial.m_vHeaders = {{"Content-Range", "bytes 0-4/100"}};
    harness.m_pFake->setResult("readBlob", resPartial);
    auto ctxRequest = makeCtx("GET", "GET /v1/blobs/{id}");
    setParam(ctxRequest, "id", "blob1");
    setHeader(ctxRequest, "range", "bytes=0-4");
    setHeader(ctxRequest, "if-none-match", "\"etag-1\"");
    setHeader(ctxRequest, "if-range", "\"etag-1\"");
    harness.m_upGateway->handle(ctxRequest);
    check(harness.m_pFake->m_strBlobRange == "bytes=0-4", "Range 头原样转发给引擎");
    check(harness.m_pFake->m_strBlobIfNoneMatch == "\"etag-1\"", "If-None-Match 头原样转发");
    check(harness.m_pFake->m_strBlobIfRange == "\"etag-1\"", "If-Range 头原样转发");
    check(!harness.m_pFake->m_bBlobHead, "GET 翻译为 bHead=false");
    check(ctxRequest.m_resResponse.m_nStatus == 206, "206 Partial Content 状态透传");
    check(ctxRequest.m_resResponse.headerOr("Content-Range") == "bytes 0-4/100",
          "Content-Range 响应头透传");

    // 304 Not Modified 透传。
    Harness harness304;
    harness304.m_pFake->setResult("readBlob", EngineResult{304, Json::object()});
    auto ctx304 = makeCtx("GET", "GET /v1/blobs/{id}");
    setParam(ctx304, "id", "blob1");
    setHeader(ctx304, "if-none-match", "\"etag-1\"");
    harness304.m_upGateway->handle(ctx304);
    check(ctx304.m_resResponse.m_nStatus == 304, "304 Not Modified 状态透传");

    // 416 Range Not Satisfiable + Content-Range: bytes */size 透传。
    Harness harness416;
    EngineResult res416 = errResult(416, "range_not_satisfiable", "区间不可满足");
    res416.m_vHeaders = {{"Content-Range", "bytes */100"}};
    harness416.m_pFake->setResult("readBlob", res416);
    auto ctx416 = makeCtx("GET", "GET /v1/blobs/{id}");
    setParam(ctx416, "id", "blob1");
    setHeader(ctx416, "range", "bytes=200-300");
    harness416.m_upGateway->handle(ctx416);
    check(ctx416.m_resResponse.m_nStatus == 416, "416 状态透传");
    check(ctx416.m_resResponse.headerOr("Content-Range") == "bytes */100",
          "416 的 Content-Range: bytes */size 透传");
    note("网关不计算 206/304/416（判定在 common/range.cpp）；readBlob 无 If-Match 入参，"
         "故 412 不在 blob 网关翻译范围");
}

// ---- 5. 分页与游标 ----
void testPaginationAndCursor() {
    // listVersions：limit/cursor/canWrite 翻译。
    Harness harness;
    harness.m_pFake->setResult(
        "listVersions", EngineResult{200, Json{{"items", Json::array()}, {"next_cursor", "c-next"}}});
    auto ctxRequest = makeCtx("GET", "GET /v1/packages/{id}/versions");
    setParam(ctxRequest, "id", "pkg1");
    setQuery(ctxRequest, "limit=10&cursor=c1");
    ctxRequest.m_bCanWrite = true;
    harness.m_upGateway->handle(ctxRequest);
    check(harness.m_pFake->m_nListVersionsLimit == 10, "limit 查询参数翻译为引擎入参");
    check(harness.m_pFake->m_strListVersionsCursor == "c1", "cursor 查询参数翻译为引擎入参");
    check(harness.m_pFake->m_bListVersionsCanWrite, "can_write 上下文透传给引擎");
    // next_cursor 透传到响应体。
    check(sp::parseJsonStrict(ctxRequest.m_resResponse.m_strBody).value("next_cursor", "") ==
              "c-next",
          "next_cursor 透传回响应体");

    // limit 缺省 -> 默认 50。
    Harness harnessDefault;
    auto ctxDefault = makeCtx("GET", "GET /v1/packages/{id}/versions");
    setParam(ctxDefault, "id", "pkg1");
    harnessDefault.m_upGateway->handle(ctxDefault);
    check(harnessDefault.m_pFake->m_nListVersionsLimit == 50, "limit 缺省为 50");
    check(harnessDefault.m_pFake->m_strListVersionsCursor.empty(), "cursor 缺省为空串");

    // limit 边界：0 / 201 / 非数字 -> 400 invalid_request。
    for (const std::string &strBad : std::vector<std::string>{"limit=0", "limit=201", "limit=abc",
                                                 "limit=-1"}) {
        Harness harnessBad;
        auto ctxBad = makeCtx("GET", "GET /v1/packages/{id}/versions");
        setParam(ctxBad, "id", "pkg1");
        setQuery(ctxBad, strBad);
        harnessBad.m_upGateway->handle(ctxBad);
        checkResponseError(ctxBad, 400, "invalid_request",
                    "非法分页参数 " + strBad + " -> 400");
    }
    // limit 边界内：1 与 200 合法。
    for (const std::string &strOk : std::vector<std::string>{"limit=1", "limit=200"}) {
        Harness harnessOk;
        auto ctxOk = makeCtx("GET", "GET /v1/packages/{id}/versions");
        setParam(ctxOk, "id", "pkg1");
        setQuery(ctxOk, strOk);
        bool bThrew = false;
        try {
            harnessOk.m_upGateway->handle(ctxOk);
        } catch (...) {
            bThrew = true;
        }
        check(!bThrew, "合法分页参数 " + strOk + " 被接受");
    }

    // listPackages：device/task/from/to/tags/limit/cursor 翻译，重复键首值胜出。
    Harness harnessQuery;
    auto ctxQuery = makeCtx("GET", "GET /v1/packages");
    setQuery(ctxQuery, "device=devA&device=devB&task=t1&from=2020&to=2021&tags.env=prod&"
                       "tags.env=dup&limit=5&cursor=cc&limit=99");
    harnessQuery.m_upGateway->handle(ctxQuery);
    const PackageQuery &queryGot = harnessQuery.m_pFake->m_capturedQuery;
    check(queryGot.m_optDevice.value_or("") == "devA", "重复 device 取首值");
    check(queryGot.m_optTask.value_or("") == "t1", "task 翻译");
    check(queryGot.m_optFrom.value_or("") == "2020", "from 翻译");
    check(queryGot.m_optTo.value_or("") == "2021", "to 翻译");
    check(queryGot.m_mapTags.count("env") == 1 && queryGot.m_mapTags.at("env") == "prod",
          "tags.env 翻译且重复键首值胜出");
    check(queryGot.m_nLimit == 5, "重复 limit 取首值");
    check(queryGot.m_optCursor.value_or("") == "cc", "cursor 翻译");

    // 非法/不透明游标：网关按不透明串原样转发（校验在引擎侧）。
    Harness harnessCursor;
    auto ctxCursor = makeCtx("GET", "GET /v1/packages/{id}/versions");
    setParam(ctxCursor, "id", "pkg1");
    setQuery(ctxCursor, "cursor=%21%21bad%3D%3D");  // 百分号编码的 !!bad==
    harnessCursor.m_upGateway->handle(ctxCursor);
    check(harnessCursor.m_pFake->m_strListVersionsCursor == "!!bad==",
          "游标百分号解码后原样透传（网关不判定游标合法性）");
}

// ---- 6. 请求头与路径解析 ----
void testPathParamValidation() {
    // 缺失路径参数 -> 400 invalid_request。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/uploads/{id}");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                    "缺失路径参数 id -> 400");
    }
    // pathInt 溢出（> 2147483647）-> 400。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/packages/{id}/versions/{version}");
        setParam(ctxRequest, "id", "pkg1");
        setParam(ctxRequest, "version", "2147483648");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                    "version 超出 int 范围 -> 400");
    }
    // pathInt 非数字 -> 400（parseUint64）。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/packages/{id}/versions/{version}");
        setParam(ctxRequest, "id", "pkg1");
        setParam(ctxRequest, "version", "abc");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                    "version 非数字 -> 400");
    }
    // requireUint64Path（episode）超长数字 -> 400。
    {
        Harness harness;
        auto ctxRequest =
            makeCtx("GET", "GET /v1/packages/{id}/versions/{version}/annotation/episodes/{episode}");
        setParam(ctxRequest, "id", "pkg1");
        setParam(ctxRequest, "version", "1");
        setParam(ctxRequest, "episode", "18446744073709551616");  // 2^64，超 20 字符解析范围
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                    "episode 超 uint64 范围 -> 400");
    }
}

// ---- WebAuthBackend 出口 + throwIfError（Retry-After / audit）----
void testWebAuthBackend() {
    // login 成功：会话明文取自 session_token。
    {
        Harness harness;
        harness.m_pFake->setResult(
            "webLogin", EngineResult{200, Json{{"session_token", "plain-1"}, {"user", "alice"}}});
        const sp::WebAuthLogin resLogin = harness.m_upGateway->login("alice", "pw", "browser", "1.2.3.4");
        check(resLogin.m_strSessionPlain == "plain-1", "login 返回会话明文");
        check(resLogin.m_jsPublic.value("user", "") == "alice", "login 返回公开 JSON");
        check(harness.m_pFake->m_strLoginClient == "browser" && harness.m_pFake->m_strLoginIp == "1.2.3.4",
              "login 翻译 client/clientIp 入参");
    }
    // login 限流：429 + Retry-After 头透传到 Error.m_optHeader。
    {
        Harness harness;
        EngineResult resLimited = errResult(429, "rate_limited", "登录过于频繁");
        resLimited.m_vHeaders = {{"Retry-After", "30"}};
        harness.m_pFake->setResult("webLogin", resLimited);
        bool bGotRetryAfter = false;
        try {
            harness.m_upGateway->login("alice", "pw", "browser", "1.2.3.4");
        } catch (const sp::Error &errThrown) {
            ++g_nChecks;
            bGotRetryAfter = errThrown.m_nStatus == 429 && errThrown.m_strCode == "rate_limited" &&
                             errThrown.m_optHeader.has_value() &&
                             errThrown.m_optHeader->first == "Retry-After" &&
                             errThrown.m_optHeader->second == "30";
        }
        check(bGotRetryAfter, "429 限流透传 Retry-After 头到 Error");
    }
    // throwIfError：audit 字段取自原始结果，且不进响应体。
    {
        Harness harness;
        Json jsAuditError = {
            {"error",
             {{"code", "invalid_credentials"},
              {"message", "口令错误"},
              {"audit", {{"reason", "bad_password"}}}}}};
        harness.m_pFake->setResult("webLogin", EngineResult{401, std::move(jsAuditError)});
        bool bAuditOk = false;
        try {
            harness.m_upGateway->login("alice", "pw", "browser", "1.2.3.4");
        } catch (const sp::Error &errThrown) {
            ++g_nChecks;
            bAuditOk = errThrown.m_vAudit.size() == 1 && errThrown.m_vAudit[0].first == "reason" &&
                       errThrown.m_vAudit[0].second == "bad_password";
        }
        check(bAuditOk, "错误 audit 字段被提取到 Error.m_vAudit（供审计，不入响应体）");
    }
    // login 经 throwIfError 的 node_not_member -> 503。
    {
        Harness harness;
        harness.m_pFake->setResult("webLogin", errResult(409, "node_not_member", "x"));
        checkThrows([&] { harness.m_upGateway->login("a", "p", "browser", "ip"); }, 503,
                    "node_not_member", "login 阶段 node_not_member -> 503");
    }
    // resolveSession：401 session_expired -> 抛错。
    {
        Harness harness;
        harness.m_pFake->setResult("webSession", errResult(401, "session_expired", "会话已过期"));
        checkThrows([&] { harness.m_upGateway->resolveSession("plain", ""); }, 401, "session_expired",
                    "会话过期 -> 抛 401 session_expired");
    }
    // resolveSession：401 其它码（未知会话）-> nullopt（回退旧 Token 路径）。
    {
        Harness harness;
        harness.m_pFake->setResult("webSession", errResult(401, "unknown_session", "无此会话"));
        const auto optSession = harness.m_upGateway->resolveSession("plain", "");
        ++g_nChecks;
        check(!optSession.has_value(), "未知会话 401 -> 返回 nullopt（不抛）");
    }
    // resolveSession：200 -> 填充 WebSessionInfo，摘要为 tokenDigest(明文)。
    {
        Harness harness;
        harness.m_pFake->setResult(
            "webSession",
            EngineResult{200, Json{{"user_id", "u1"},
                                   {"username", "alice"},
                                   {"admin", true},
                                   {"project_id", "p1"},
                                   {"can_write", true},
                                   {"session_kind", "program"},
                                   {"projects", Json::array()}}});
        const auto optSession = harness.m_upGateway->resolveSession("plain-token", "p1");
        ++g_nChecks;
        check(optSession.has_value(), "有效会话 -> 返回 WebSessionInfo");
        if (optSession.has_value()) {
            check(optSession->m_strUserId == "u1" && optSession->m_bAdmin &&
                      optSession->m_strProjectId == "p1" && optSession->m_bCanWrite,
                  "会话字段正确填充");
            check(optSession->m_strDigest == sp::tokenDigest("plain-token"),
                  "会话摘要为明文的 SHA-256（明文不入引擎）");
        }
        check(harness.m_pFake->m_strWebSessionDigest == sp::tokenDigest("plain-token"),
              "网关传入引擎的是摘要而非明文");
        check(harness.m_pFake->m_strWebSessionProject == "p1", "请求项目视图透传给 webSession");
    }
    // resolveSession：非 401 非 200（503）-> 经 throwIfError 抛错。
    {
        Harness harness;
        harness.m_pFake->setResult("webSession", errResult(503, "service_unavailable", "无 Leader"));
        checkThrows([&] { harness.m_upGateway->resolveSession("plain", ""); }, 503,
                    "service_unavailable", "会话解析遇 503 -> 抛错");
    }
    // selectProject / logout / renewCsrf 成功路径（204 不抛）。
    {
        Harness harness;
        harness.m_pFake->setResult("webSelectProject", EngineResult{200, Json{{"current_project_id", "p2"}}});
        sp::WebSessionInfo session;
        session.m_strDigest = "dig";
        const Json jsSel = harness.m_upGateway->selectProject(session, "p2");
        check(jsSel.value("current_project_id", "") == "p2", "selectProject 返回引擎正文");
        harness.m_pFake->setResult("webLogout", EngineResult{204, Json()});
        bool bThrew = false;
        try {
            harness.m_upGateway->logout("dig");
            harness.m_pFake->setResult("webRenewCsrf", EngineResult{200, Json::object()});
            harness.m_upGateway->renewCsrf(session, "new-csrf");
        } catch (...) {
            bThrew = true;
        }
        check(!bThrew, "logout(204)/renewCsrf(200) 成功不抛");
    }
    // projectsForSession 复用已解析列表（不再回引擎）。
    {
        Harness harness;
        sp::WebSessionInfo session;
        session.m_jsProjects = Json::array({Json{{"id", "p1"}}});
        check(harness.m_upGateway->projectsForSession(session).size() == 1,
              "projectsForSession 返回会话内已带的项目列表");
    }
}

// ---- stagingBytes / collectMetrics 翻译 ----
void testStagingBytes() {
    {
        Harness harness;
        // 引擎产出的是无符号整数（engine_blob.cpp 的 0ULL / stagingBytes() 返回值）；
        // 这里必须用 4096ULL，否则 JSON 是有符号数，网关按契约返回 nullopt。
        harness.m_pFake->setResult("collectMetrics",
                                  EngineResult{200, Json{{"staging_bytes", 4096ULL}}});
        const auto optBytes = harness.m_upGateway->stagingBytes();
        ++g_nChecks;
        check(optBytes.has_value() && *optBytes == 4096ULL, "staging_bytes 采集成功返回值");
    }
    {
        Harness harness;
        harness.m_pFake->setResult("collectMetrics", EngineResult{200, Json{{"staging_bytes", nullptr}}});
        check(!harness.m_upGateway->stagingBytes().has_value(), "staging_bytes 为 null -> nullopt");
    }
    {
        Harness harness;
        harness.m_pFake->setResult("collectMetrics", errResult(503, "service_unavailable", "x"));
        check(!harness.m_upGateway->stagingBytes().has_value(), "collectMetrics 非 200 -> nullopt");
    }
    {
        Harness harness;
        harness.m_pFake->setResult("collectMetrics", EngineResult{200, Json{{"other", 1}}});
        check(!harness.m_upGateway->stagingBytes().has_value(), "缺 staging_bytes 字段 -> nullopt");
    }
}

// ---- runMaintenance / isClusterVoter / ready / 空引擎守卫 ----
void testMaintenanceAndGuards() {
    // runMaintenance 调用后台回收方法并按 collectMetrics 发布 gauge。
    Harness harness;
    harness.m_pFake->setResult(
        "collectMetrics",
        EngineResult{200, Json{{"term", 5}, {"role", "leader"}, {"commit_index", 100},
                               {"applied_index", 90}, {"apply_lag", 10}, {"staging_files", 3}}});
    harness.m_upGateway->runMaintenance();
    check(harness.m_pFake->called("recoverAssembling") && harness.m_pFake->called("expireStaleUploads") &&
              harness.m_pFake->called("cleanupTemporaryDirs"),
          "runMaintenance 触发上传/装配回收");
    // P0-2：gauge 发布已从维护循环拆到独立的只读刷新路径（METRICS_REFRESH_SECONDS）。
    // 维护循环本身不再采集——两条路径解耦后，apply_lag 才能秒级刷新而不必等 300s。
    {
        Harness harnessRefresh;
        harnessRefresh.m_pFake->setResult(
            "collectMetrics",
            EngineResult{200, Json{{"term", 77}, {"role", "leader"}, {"commit_index", 1},
                                   {"applied_index", 1}, {"apply_lag", 0},
                                   {"staging_files", 0}, {"write_budget_reserved_bytes", uint64_t{4096}}}});
        harnessRefresh.m_upGateway->runMaintenance();
        check(sp::Metrics::instance().render().find("sp_raft_term 77") == std::string::npos,
              "runMaintenance 不再发布运行时 gauge（已拆到独立刷新）");
        harnessRefresh.m_upGateway->refreshRuntimeMetrics();
        const std::string strRefreshed = sp::Metrics::instance().render();
        check(strRefreshed.find("sp_raft_is_leader 1") != std::string::npos,
              "refreshRuntimeMetrics 发布 leader gauge=1");
        check(strRefreshed.find("sp_raft_term 77") != std::string::npos,
              "refreshRuntimeMetrics 发布 term gauge");
        check(strRefreshed.find("sp_write_budget_reserved_bytes 4096") != std::string::npos &&
                  strRefreshed.find("sp_write_budget_sample_valid 1") != std::string::npos,
              "refreshRuntimeMetrics 暴露有效的 WriteBudget 在途预约量");
        harnessRefresh.m_pFake->setResult("collectMetrics", errResult(503, "service_unavailable", "metrics unavailable"));
        harnessRefresh.m_upGateway->refreshRuntimeMetrics();
        check(sp::Metrics::instance().render().find("sp_write_budget_sample_valid 0") != std::string::npos,
              "指标获取失败后不能把旧 WriteBudget 误判为有效新样本");
    }
    harness.m_upGateway->refreshRuntimeMetrics();
    const std::string strMetrics = sp::Metrics::instance().render();
    check(strMetrics.find("sp_raft_is_leader 1") != std::string::npos, "leader 角色发布 gauge=1");
    check(strMetrics.find("sp_raft_term 5") != std::string::npos, "term gauge 发布");

    // isClusterVoter 透传引擎。
    harness.m_pFake->m_bClusterVoter = false;
    check(!harness.m_upGateway->isClusterVoter(), "isClusterVoter 透传引擎(false)");
    harness.m_pFake->m_bClusterVoter = true;
    check(harness.m_upGateway->isClusterVoter(), "isClusterVoter 透传引擎(true)");

    // ready 透传引擎 detail。
    harness.m_pFake->m_bReady = false;
    harness.m_pFake->m_strReadyDetail = "no-leader";
    std::string strDetail;
    check(!harness.m_upGateway->ready(strDetail) && strDetail == "no-leader", "ready 透传引擎");
    check(!harness.m_upGateway->authReady(strDetail), "authReady 复用 ready");

    // 空引擎守卫：注入 nullptr 时 guarded 方法安全返回（不解引用空指针）。
    sp::EngineGateway gatewayNull(sp::Config{}, nullptr);
    std::string strNullDetail;
    check(!gatewayNull.ready(strNullDetail) && strNullDetail == "引擎未启动", "空引擎 ready 返回 false");
    check(!gatewayNull.stagingBytes().has_value(), "空引擎 stagingBytes 返回 nullopt");
    gatewayNull.runMaintenance();  // 不应崩溃
    gatewayNull.refreshRuntimeMetrics();  // 空引擎刷新同样无操作
    gatewayNull.stop();            // 不应崩溃
    check(true, "空引擎 runMaintenance/refreshRuntimeMetrics/stop 安全无操作");
}

// ---- 未知路由 -> 500 ----
void testUnknownRoute() {
    Harness harness;
    auto ctxRequest = makeCtx("GET", "GET /v1/nonexistent");
    harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 500, "internal_error",
                "无匹配处理器 -> 500 internal_error");
}

// ---- 转换任务/上传校验分支 ----
void testConversionAndUploadValidation() {
    // heartbeat progress > 100 -> 400。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/{id}/heartbeat");
        setParam(ctxRequest, "id", "conv1");
        setBody(ctxRequest, R"({"progress":101,"worker_id":"w"})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                    "progress>100 -> 400");
    }
    // heartbeat progress 合法 -> 翻译入参。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/{id}/heartbeat");
        setParam(ctxRequest, "id", "conv1");
        setBody(ctxRequest, R"({"progress":50,"worker_id":"w"})");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_nHeartbeatProgress == 50, "progress 翻译入参");
    }
    // 超范围整数：必须先按 uint64 原类型拒绝，不能 static_cast<int> 折成另一个有效值。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/{id}/heartbeat");
        setParam(ctxRequest, "id", "conv1");
        // 2^32 + 101 缩窄成 int 后为 101（看似合法），所以必须在缩窄前拒绝。
        setBody(ctxRequest, R"({"progress":4294967397,"worker_id":"w"})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                           "progress 超 int 范围 -> 400（不缩窄）");
    }
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions");
        setHeader(ctxRequest, "idempotency-key", "k-big-source");
        // 2^32 + 1 缩窄成 int 后为 1。
        setBody(ctxRequest,
                R"({"source_package_id":")" + kId32 +
                    R"(","source_version":4294967297,"converter":"c"})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                           "source_version 超 int 范围 -> 400（不缩窄）");
    }
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/{id}/complete");
        setParam(ctxRequest, "id", "conv1");
        setBody(ctxRequest,
                R"({"worker_id":"w","result_package_id":")" + kId32 +
                    R"(","result_version":4294967297})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                           "result_version 超 int 范围 -> 400（不缩窄）");
    }
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/packages/{id}/versions");
        setParam(ctxRequest, "id", "p");
        setHeader(ctxRequest, "idempotency-key", "k-big-parent");
        setBody(ctxRequest, R"({"expected_parent_version":4294967296})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                           "expected_parent_version 超 int 范围 -> 400（不缩窄）");
    }
    // createConversion：parameters 非对象 -> 400。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions");
        setHeader(ctxRequest, "idempotency-key", "k1");
        setBody(ctxRequest,
                R"({"source_package_id":")" + kId32 + R"(","source_version":1,"converter":"c",)"
                R"("parameters":123})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                    "parameters 非对象 -> 400");
    }
    // 写端点缺 Idempotency-Key -> 400（validateIdempotencyKey）。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/packages");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                    "创建数据包缺 Idempotency-Key -> 400");
    }
    // 流式上传：BodyReader 存在时走 putPartStream，顺序读出正文。
    {
        Harness harness;
        auto ctxRequest = makeCtx("PUT", "PUT /v1/uploads/{id}/parts/{number}");
        setParam(ctxRequest, "id", "up1");
        setParam(ctxRequest, "number", "3");
        TestBodyReader reader("streamed-bytes");
        ctxRequest.m_pBodyReader = &reader;
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->lastCall() == "putPartStream", "有 BodyReader -> 走流式上传");
        check(harness.m_pFake->m_strStreamBody == "streamed-bytes", "流式正文顺序读出");
        check(harness.m_pFake->m_u64StreamLength == 14, "流式长度翻译自 remaining()");
    }
    // 缓冲上传：无 BodyReader 时走 putPart，正文取自 m_strBody。
    {
        Harness harness;
        auto ctxRequest = makeCtx("PUT", "PUT /v1/uploads/{id}/parts/{number}");
        setParam(ctxRequest, "id", "up1");
        setParam(ctxRequest, "number", "1");
        setBody(ctxRequest, "buffered");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->lastCall() == "putPart", "无 BodyReader -> 走缓冲上传");
        check(harness.m_pFake->m_strUploadBody == "buffered", "缓冲正文取自 m_strBody");
    }
}

// ---- 领取能力集合的网关翻译与结构校验 ----
void testConversionClaimCapabilities() {
    // 带 capabilities：按契约形状翻译为引擎的 3 参调用，未知字段不进入能力集合。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/claim");
        setBody(ctxRequest,
                R"({"worker_id":"w-cap","capabilities":{"converters":[)"
                R"({"name":"lerobot-event-qc","version":"0.4.0","extra":"x"}],)"
                R"("modes":["annotated_multimodal_v1"],"report_schema_versions":["2"],)"
                R"("qc_rule_versions":["qc_v3.0"],"extractor_versions":["fx_v2.0"],)"
                R"("config_contract_versions":["1"]}})");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->lastCall() == "claimConversion" &&
                  harness.m_pFake->m_bClaimWithCapabilities,
              "领取能力：带 capabilities 走 3 参引擎接口");
        const Json &jsCaps = harness.m_pFake->m_jsClaimCapabilities;
        check(jsCaps.value("converters", Json::array()).size() == 1 &&
                  jsCaps["converters"][0].value("name", "") == "lerobot-event-qc" &&
                  jsCaps["converters"][0].value("version", "") == "0.4.0" &&
                  !jsCaps["converters"][0].contains("extra") &&
                  jsCaps.value("modes", Json::array()) ==
                      Json::array({"annotated_multimodal_v1"}) &&
                  jsCaps.value("extractor_versions", Json::array()) ==
                      Json::array({"fx_v2.0"}) &&
                  jsCaps.value("config_contract_versions", Json::array()) == Json::array({"1"}),
              "领取能力：能力集合按契约形状翻译（未知字段忽略）");
    }
    // 缺省 capabilities：仍走引擎 3 参入口，声明为空，表示旧 Worker。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/claim");
        setBody(ctxRequest, R"({"worker_id":"w-old"})");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->lastCall() == "claimConversion" &&
                  !harness.m_pFake->m_jsClaimCapabilities.is_object(),
              "领取能力：缺省 capabilities 走旧口径（空声明）");
    }
    // capabilities 非对象 -> 400。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/claim");
        setBody(ctxRequest, R"({"capabilities":[]})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request", "capabilities 非对象 -> 400");
    }
    // converters 条目缺 name -> 400。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/claim");
        setBody(ctxRequest, R"({"capabilities":{"converters":[{"version":"1"}]}})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request", "converters 缺 name -> 400");
    }
    // 字符串列表条目类型不符 -> 400。
    for (const char *szField : {"modes", "config_contract_versions"}) {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/conversions/claim");
        setBody(ctxRequest, sp::dumpJson({{"capabilities", {{szField, Json::array({1})}}}}));
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                           std::string(szField) + " 条目非字符串 -> 400");
    }
}

// ---- 标注租约剩余（attachLeaseRemaining）----
void testAnnotationLeaseRemaining() {
    // episode 响应含 lease.expires_at（未来）-> 附 lease_remaining_ms。
    Harness harness;
    // 用 2100 而非 2999：TimePoint 是纳秒精度的 int64，可表示上限约 2262-04-11，
    // 2999 会超范围（parseRfc3339 已改为返回 nullopt，见 common/timeutil.cpp）。
    const std::string strFuture = "2100-01-01T00:00:00Z";
    harness.m_pFake->setResult(
        "annotationGetEpisode",
        EngineResult{200, Json{{"lease", {{"expires_at", strFuture}}}}});
    auto ctxRequest = makeCtx("GET", "GET /v1/packages/{id}/versions/{version}/annotation/episodes/{episode}");
    setParam(ctxRequest, "id", "pkg1");
    setParam(ctxRequest, "version", "1");
    setParam(ctxRequest, "episode", "0");
    harness.m_upGateway->handle(ctxRequest);
    const Json jsOut = sp::parseJsonStrict(ctxRequest.m_resResponse.m_strBody);
    check(jsOut["lease"].contains("lease_remaining_ms") &&
              jsOut["lease"]["lease_remaining_ms"].get<int64_t>() > 0,
          "未来 expires_at -> 附正的 lease_remaining_ms");

    // expires_at 缺失 -> 不附字段。
    Harness harnessNo;
    harnessNo.m_pFake->setResult("annotationGetEpisode",
                                 EngineResult{200, Json{{"lease", Json::object()}}});
    auto ctxNo = makeCtx("GET", "GET /v1/packages/{id}/versions/{version}/annotation/episodes/{episode}");
    setParam(ctxNo, "id", "pkg1");
    setParam(ctxNo, "version", "1");
    setParam(ctxNo, "episode", "0");
    harnessNo.m_upGateway->handle(ctxNo);
    const Json jsNo = sp::parseJsonStrict(ctxNo.m_resResponse.m_strBody);
    check(!jsNo["lease"].contains("lease_remaining_ms"), "缺 expires_at -> 不附 lease_remaining_ms");

    // claim 响应顶层带 expires_at -> 附 lease_remaining_ms。
    Harness harnessClaim;
    harnessClaim.m_pFake->setResult(
        "annotationClaim", EngineResult{200, Json{{"lease_token", "t"}, {"expires_at", strFuture}}});
    auto ctxClaim = makeCtx("POST", "POST /v1/packages/{id}/annotation/episodes/{episode}/claim");
    setParam(ctxClaim, "id", "pkg1");
    setParam(ctxClaim, "episode", "7");
    harnessClaim.m_upGateway->handle(ctxClaim);
    const Json jsClaim = sp::parseJsonStrict(ctxClaim.m_resResponse.m_strBody);
    check(jsClaim.contains("lease_remaining_ms"), "claim 成功响应附 lease_remaining_ms");
}

// ---- 管理端点：受信构造 + 幂等键强制 + node_not_member ----
void testAdminEndpoints() {
    // 写端点缺 Idempotency-Key -> 400。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/admin/projects");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        setBody(ctxRequest, R"({"name":"proj"})");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                    "管理写端点缺 Idempotency-Key -> 400");
    }
    // GET 列表：limit/cursor 翻译（adminLimit 缺省 50）。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/admin/projects");
        setQuery(ctxRequest, "limit=20&cursor=ac");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->lastCall() == "adminListProjects", "GET /v1/admin/projects 分派");
        check(harness.m_pFake->m_nAdminLimit == 20 && harness.m_pFake->m_strAdminCursor == "ac",
              "管理列表 limit/cursor 翻译");
    }
    // POST 创建项目：带幂等键 -> 调用引擎并透传状态。
    {
        Harness harness;
        harness.m_pFake->setResult("adminCreateProject", EngineResult{201, Json{{"project_id", "p9"}}});
        auto ctxRequest = makeCtx("POST", "POST /v1/admin/projects");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        setHeader(ctxRequest, "idempotency-key", "idem-1");
        setBody(ctxRequest, R"({"name":"proj"})");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->lastCall() == "adminCreateProject", "创建项目分派到引擎");
        check(ctxRequest.m_resResponse.m_nStatus == 201, "管理创建成功透传 201");
    }
    // 管理写端点的 node_not_member -> 503（经 fnRespond 规范化）。
    {
        Harness harness;
        harness.m_pFake->setResult("adminCreateProject", errResult(409, "node_not_member", "x"));
        auto ctxRequest = makeCtx("POST", "POST /v1/admin/projects");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        setHeader(ctxRequest, "idempotency-key", "idem-2");
        setBody(ctxRequest, R"({"name":"proj"})");
        harness.m_upGateway->handle(ctxRequest);
        check(ctxRequest.m_resResponse.m_nStatus == 503, "管理写端点 node_not_member -> 503");
    }
}

// ---- AI 任务创建仍 fail-closed ----
void testAiTaskCreateFailClosed() {
    Harness harness;
    auto ctxRequest = makeCtx("POST", "POST /v1/ai-tasks");
    ctxRequest.m_bWebSession = true;
    ctxRequest.m_strProjectId = "project-ai";
    ctxRequest.m_infoSession.m_bAdmin = true;
    ctxRequest.m_infoSession.m_strUserId = "user-ai";
    setBody(ctxRequest,
            R"({"package_id":"pkg-source","source_version":3,"source_manifest_digest":")" +
                kSha64 +
                R"(","episode_index":7,"task_kind":"ANNOTATION_CANDIDATE","start_us":0,"end_us":9000000,"modalities":["image","state"],"config_revision":1,"outbound_consent":true})");
    setHeader(ctxRequest, "idempotency-key", "idem-ai-http");
    bool bThrew = false;
    try {
        harness.m_upGateway->handle(ctxRequest);
    } catch (const sp::Error &) {
        bThrew = true;
    }
    check(!bThrew && ctxRequest.m_resResponse.m_nStatus == 501,
          "AI 任务 POST 在准入未完成前 fail-closed 501");
    check(ctxRequest.m_resResponse.m_strBody.find("ai_create_unavailable") !=
              std::string::npos,
          "AI 任务 POST 错误码为 ai_create_unavailable");
}

void testAiQcQueueGateway() {
    Harness harness;
    const auto fnRequest = [] { return makeCtx("GET", "GET /v1/ai-tasks/next-qc"); };
    auto browser = fnRequest();
    browser.m_infoSession.m_strKind = "browser";
    browser.m_infoSession.m_bAdmin = true;
    harness.m_upGateway->handle(browser);
    check(browser.m_resResponse.m_nStatus == 403 && !harness.m_pFake->called("aiNextQcTask"),
          "管理员浏览器会话不得读取 AI Worker 队列");

    auto worker = fnRequest();
    worker.m_infoSession.m_strKind = "ai_worker";
    setHeader(worker, "x-ai-queue-after", kId32);
    harness.m_pFake->setResult("aiNextQcTask", {200, {{"task_id", kId32}}});
    harness.m_upGateway->handle(worker);
    check(worker.m_resResponse.m_nStatus == 200 && harness.m_pFake->m_strAiQueueAfter == kId32,
          "专用 Worker 队列透传规范化游标");

    harness.m_pFake->resetCalls();
    auto duplicate = fnRequest();
    duplicate.m_infoSession.m_strKind = "ai_worker";
    setHeader(duplicate, "x-ai-queue-after", kId32);
    setHeader(duplicate, "x-ai-queue-after", kId32);
    harness.m_upGateway->handle(duplicate);
    check(duplicate.m_resResponse.m_nStatus == 400 && !harness.m_pFake->called("aiNextQcTask"),
          "拒绝重复的队列游标头");
}

// AI 能力/任务 GET：与主动学习一致，显式要求当前项目 + data.read；管理员放行。
// 专用 Worker 的 next-qc 不在闸门内（其路由与身份约束独立）。
void testAiReadProjectPermission() {
    struct ReadCase {
        const char *m_szRoute;
        const char *m_szCall;
    };
    const std::vector<ReadCase> vCases = {
        {"GET /v1/ai/capability", "aiCapability"},
        {"GET /v1/ai-tasks/{id}", "aiGetTask"},
        {"GET /v1/ai-tasks/{id}/result", "aiGetTaskResult"}};
    for (const auto &item : vCases) {
        const std::string strRoute(item.m_szRoute);
        const std::string strCall(item.m_szCall);

        // 未选项目：403 project_required，且不触达引擎。
        {
            Harness harness;
            auto ctxRequest = makeCtx("GET", strRoute);
            ctxRequest.m_strProjectId.clear();
            ctxRequest.m_bWebSession = true;
            setParam(ctxRequest, "id", kId32);
            harness.m_upGateway->handle(ctxRequest);
            checkResponseError(ctxRequest, 403, "project_required",
                               strRoute + " 未选项目 -> 403");
            check(!harness.m_pFake->called(strCall),
                  strRoute + " 未选项目不触达引擎");
        }

        // 非管理员且没有 data.read：403，且不触达引擎。
        {
            Harness harness;
            auto ctxRequest = makeCtx("GET", strRoute);
            ctxRequest.m_strProjectId = "proj-selected";
            ctxRequest.m_bWebSession = true;
            ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.manage"});
            setParam(ctxRequest, "id", kId32);
            harness.m_upGateway->handle(ctxRequest);
            checkResponseError(ctxRequest, 403, "forbidden",
                               strRoute + " 缺 data.read -> 403");
            check(!harness.m_pFake->called(strCall),
                  strRoute + " 缺 data.read 不触达引擎");
        }

        // 非管理员持有 data.read：按当前项目放行。
        {
            Harness harness;
            auto ctxRequest = makeCtx("GET", strRoute);
            ctxRequest.m_strProjectId = "proj-selected";
            ctxRequest.m_bWebSession = true;
            ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.read"});
            setParam(ctxRequest, "id", kId32);
            harness.m_upGateway->handle(ctxRequest);
            check(ctxRequest.m_resResponse.m_nStatus == 200 &&
                      harness.m_pFake->called(strCall),
                  strRoute + " 有 data.read 放行");
            check(harness.m_pFake->m_strAiAdminProject == "proj-selected",
                  strRoute + " 读取使用当前项目");
        }

        // 管理员按管理员身份放行，不要求 data.read。
        {
            Harness harness;
            auto ctxRequest = makeCtx("GET", strRoute);
            ctxRequest.m_strProjectId = "proj-selected";
            ctxRequest.m_bWebSession = true;
            ctxRequest.m_infoSession.m_bAdmin = true;
            ctxRequest.m_infoSession.m_jsPermissions = Json::array();
            setParam(ctxRequest, "id", kId32);
            harness.m_upGateway->handle(ctxRequest);
            check(ctxRequest.m_resResponse.m_nStatus == 200 &&
                      harness.m_pFake->called(strCall),
                  strRoute + " 管理员无 data.read 仍放行");
        }
    }

    // next-qc 保持 Worker 专用：普通 data.read 闸门不介入。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/ai-tasks/next-qc");
        ctxRequest.m_strProjectId = "proj-worker";
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_strKind = "ai_worker";
        ctxRequest.m_infoSession.m_jsPermissions = Json::array();
        harness.m_upGateway->handle(ctxRequest);
        check(ctxRequest.m_resResponse.m_nStatus == 200 &&
                  harness.m_pFake->called("aiNextQcTask"),
              "next-qc 不受 AI 只读 data.read 闸门影响");
    }
}

// 选定项目 + 项目权限/工作流开启的回归：AI 管理命令在命令体内自带全局 admin
// request_authorization。网关若再注入通用授权，commit 会用所选会话项目覆盖它，
// apply 因 project_id 必须为空而拒绝。这里断言这些精确路由不再收到通用注入，
// 同时未列入豁免的预览重绑仍保持原行为。
void testAiManagementCommandOwnAuthorization() {
    // 豁免通用注入不等于放宽管理员要求：网关在触达命令前仍拒绝非管理员/无会话。
    {
        Harness harness;
        sp::Route route;
        route.m_eAuthMode = sp::AuthMode::kAdminSession;
        route.m_strRequiredPermission = "admin";
        auto ctxRequest = makeCtx("PUT", "PUT /v1/admin/ai/openai-config");
        ctxRequest.m_pRoute = &route;
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_strProjectId = "proj-selected";
        ctxRequest.m_infoSession.m_bAdmin = false;
        ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.manage"});
        setBody(ctxRequest, R"({"expected_revision":0})");
        setHeader(ctxRequest, "idempotency-key", "idem-non-admin");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 403, "forbidden",
                           "AI 管理命令：非管理员 403");
        check(!harness.m_pFake->called("aiOpenAiConfigPut"),
              "AI 管理命令：非管理员不触达引擎");
    }
    {
        Harness harness;
        sp::Route route;
        route.m_eAuthMode = sp::AuthMode::kAdminSession;
        route.m_strRequiredPermission = "admin";
        auto ctxRequest = makeCtx("PUT", "PUT /v1/admin/ai/openai-config");
        ctxRequest.m_pRoute = &route;
        ctxRequest.m_bWebSession = false;
        ctxRequest.m_strProjectId = "proj-selected";
        setBody(ctxRequest, R"({"expected_revision":0})");
        setHeader(ctxRequest, "idempotency-key", "idem-no-session");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 401, "unauthorized",
                           "AI 管理命令：无会话 401");
        check(!harness.m_pFake->called("aiOpenAiConfigPut"),
              "AI 管理命令：无会话不触达引擎");
    }

    struct ManageCase {
        const char *m_szRoute;
        const char *m_szCall;
        const char *m_szBody;
        bool m_bHasPathId;
        bool m_bQc;
    };
    const std::vector<ManageCase> vCases = {
        {"PUT /v1/admin/ai/openai-config", "aiOpenAiConfigPut",
         R"({"expected_revision":0})", false, false},
        {"POST /v1/admin/features/ai", "aiSetFeatures",
         R"({"expected_revision":0})", false, false},
        {"POST /v1/admin/ai-workers", "aiRegisterWorker",
         R"({"user_id":"worker-user","project_id":"proj-path","enabled":true})", false,
         false},
        {"PUT /v1/admin/ai-workers/{id}", "aiUpdateWorker",
         R"({"expected_revision":0})", true, false},
        {"PUT /v1/admin/projects/{id}/ai-activation", "aiProjectActivationPut",
         R"({"expected_revision":0})", true, false},
        {"PUT /v1/admin/projects/{id}/ai-qc-activation", "aiProjectActivationPut",
         R"({"expected_revision":0})", true, true},
        {"POST /v1/admin/projects/{id}/ai-activation/disable",
         "aiProjectActivationDisable", R"({"expected_revision":7})", true, false},
        {"POST /v1/admin/projects/{id}/ai-qc-activation/disable",
         "aiProjectActivationDisable", R"({"expected_revision":7})", true, true},
        {"POST /v1/admin/ai-workers/{id}/credential", "aiWorkerCredentialIssue",
         R"({})", true, false},
        {"POST /v1/admin/ai-workers/{id}/credential/revoke",
         "aiWorkerCredentialRevoke", R"({})", true, false}};

    for (const auto &item : vCases) {
        const std::string strRoute(item.m_szRoute);
        const std::string strCall(item.m_szCall);
        const std::string strMethod = strRoute.substr(0, strRoute.find(' '));

        Harness harness;
        sp::Route route;
        route.m_eAuthMode = sp::AuthMode::kAdminSession;
        route.m_strRequiredPermission = "admin";
        auto ctxRequest = makeCtx(strMethod, strRoute);
        ctxRequest.m_pRoute = &route;
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_strProjectId = "proj-selected";
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin-ai";
        ctxRequest.m_infoSession.m_strDigest = kSha64;
        ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.read"});
        if (item.m_bHasPathId) setParam(ctxRequest, "id", kId32);
        setBody(ctxRequest, item.m_szBody);
        setHeader(ctxRequest, "idempotency-key", "idem-" + strCall);
        harness.m_upGateway->handle(ctxRequest);

        check(ctxRequest.m_resResponse.m_nStatus == 200,
              strRoute + " 分派成功");
        check(harness.m_pFake->called(strCall), strRoute + " 触达命令引擎入口");
        check(!harness.m_pFake->m_bAiAuthScopePresent,
              strRoute + " 不注入通用 request_authorization");
        check(harness.m_pFake->m_strAiAuthScopeProject.empty(),
              strRoute + " 不把所选项目写入命令授权");
        if (strCall == "aiProjectActivationPut") {
            check(harness.m_pFake->m_strAiAdminProject == kId32 &&
                      harness.m_pFake->m_bAiQcActivation == item.m_bQc,
                  strRoute + " 项目/QC 用途按路径与前缀透传");
        }
        if (strCall == "aiProjectActivationDisable") {
            check(harness.m_pFake->m_strAiAdminProject == kId32 &&
                      harness.m_pFake->m_u64AiExpectedRevision == 7 &&
                      harness.m_pFake->m_bAiQcActivation == item.m_bQc,
                  strRoute + " 项目/版本/QC 用途按路径与前缀透传");
        }
        if (strCall == "aiWorkerCredentialIssue" ||
            strCall == "aiWorkerCredentialRevoke") {
            check(harness.m_pFake->m_strAiAdminWorker == kId32,
                  strRoute + " Worker 取自路径");
        }
        if (strCall == "aiOpenAiConfigPut") {
            check(harness.m_pFake->m_strAiAdminUser == "admin-ai" &&
                      harness.m_pFake->m_strAiAdminSession == kSha64,
                  "模型配置保留受信操作者与会话摘要");
        }
    }

    // 未核实命令内授权的预览重绑不在豁免名单内：仍走通用注入，保持原行为。
    {
        Harness harness;
        sp::Route route;
        route.m_eAuthMode = sp::AuthMode::kAdminSession;
        route.m_strRequiredPermission = "admin";
        auto ctxRequest = makeCtx(
            "POST", "POST /v1/admin/projects/{id}/annotation-preview-rebind");
        ctxRequest.m_pRoute = &route;
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_strProjectId = "proj-selected";
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin-ai";
        setParam(ctxRequest, "id", "proj-path");
        setBody(ctxRequest,
                R"({"package_id":"pkg-source","preview_package_id":"pkg-preview","expected_preview_version":3,"expected_index_blob_id":"idx-old","preview_version":4})");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->called("annotationRebindPreview"),
              "预览重绑仍分派到引擎");
        check(harness.m_pFake->m_bAiAuthScopePresent &&
                  harness.m_pFake->m_strAiAuthScopeProject == "proj-selected" &&
                  harness.m_pFake->m_strAiAuthScopePermission == "admin",
              "未列入豁免的预览重绑仍走通用 request_authorization 注入");
    }
}

// ---- 路由分派全景（覆盖各 handle* 分支）----
void testRouteDispatch() {
    struct DispatchCase {
        std::string m_strMethod;
        std::string m_strRoute;
        std::vector<std::pair<std::string, std::string>> m_vParams;
        std::string m_strBody;
        bool m_bIdem;
        std::string m_strExpect;
    };
    const std::vector<DispatchCase> vCases = {
        {"POST", "POST /v1/uploads", {}, R"({"size":100,"sha256":")" + kSha64 + R"("})", true, "createUpload"},
        {"GET", "GET /v1/uploads", {}, "", false, "listUploads"},
        {"GET", "GET /v1/uploads/{id}", {{"id", "u"}}, "", false, "getUpload"},
        {"POST", "POST /v1/uploads/{id}/complete", {{"id", "u"}}, "", false, "completeUpload"},
        {"POST", "POST /v1/packages", {}, "", true, "createPackage"},
        {"POST", "POST /v1/packages/{id}/versions", {{"id", "p"}},
         R"({"expected_parent_version":0})", true, "createVersion"},
        {"PUT", "PUT /v1/packages/{id}/versions/{version}/manifest", {{"id", "p"}, {"version", "1"}},
         "{}", false, "setManifest"},
        {"POST", "POST /v1/packages/{id}/versions/{version}/publish", {{"id", "p"}, {"version", "1"}},
         R"({"manifest_digest":")" + kSha64 + R"("})", true, "publishVersion"},
        {"GET", "GET /v1/packages", {}, "", false, "listPackages"},
        {"GET", "GET /v1/packages/{id}/versions/{version}", {{"id", "p"}, {"version", "1"}}, "",
         false, "getVersion"},
        {"DELETE", "DELETE /v1/packages/{id}/versions/{version}", {{"id", "p"}, {"version", "1"}},
         "", false, "deleteVersion"},
        {"POST", "POST /v1/conversions", {},
         R"({"source_package_id":")" + kId32 + R"(","source_version":1,"converter":"c"})", true,
         "createConversion"},
        {"GET", "GET /v1/conversions", {}, "", false, "listConversions"},
        {"POST", "POST /v1/conversions/claim", {}, "", false, "claimConversion"},
        {"GET", "GET /v1/conversions/{id}", {{"id", "c"}}, "", false, "getConversion"},
        {"POST", "POST /v1/conversions/{id}/cancel", {{"id", "c"}}, "", false, "cancelConversion"},
        {"POST", "POST /v1/conversions/{id}/complete", {{"id", "c"}},
         R"({"worker_id":"w","result_package_id":")" + kId32 + R"(","result_version":1})", false,
         "completeConversion"},
        {"POST", "POST /v1/conversions/{id}/fail", {{"id", "c"}}, R"({"worker_id":"w","error":"e"})",
         false, "failConversion"},
        {"GET", "GET /v1/packages/{id}/versions/{version}/annotation", {{"id", "p"}, {"version", "1"}},
         "", false, "annotationCapability"},
        {"GET", "GET /v1/packages/{id}/versions/{version}/annotation/preview",
         {{"id", "p"}, {"version", "1"}}, "", false, "annotationPreviewSummary"},
        {"GET",
         "GET /v1/packages/{id}/versions/{version}/annotation/episodes/{episode}/preview",
         {{"id", "p"}, {"version", "1"}, {"episode", "0"}}, "", false,
         "annotationPreviewEpisode"},
        {"POST", "POST /v1/packages/{id}/versions/{version}/annotation/prepare",
         {{"id", "p"}, {"version", "1"}}, "", true, "annotationPrepare"},
        {"GET", "GET /v1/annotation-labels", {}, "", false, "annotationGetLabels"},
        {"PUT", "PUT /v1/annotation-labels", {}, R"({"expected_revision":0,"labels":[]})", false,
         "annotationPutLabels"},
        {"POST", "POST /v1/packages/{id}/annotation/episodes/{episode}/claim/renew",
         {{"id", "p"}, {"episode", "0"}}, R"({"lease_token":"t"})", false, "annotationRenew"},
        {"DELETE", "DELETE /v1/packages/{id}/annotation/episodes/{episode}/claim",
         {{"id", "p"}, {"episode", "0"}}, "", false, "annotationRelease"},
        {"PUT", "PUT /v1/packages/{id}/annotation/episodes/{episode}/draft",
         {{"id", "p"}, {"episode", "0"}}, R"({"lease_token":"t","expected_revision":0,"events":[]})",
         false, "annotationSaveDraft"},
        {"POST", "POST /v1/packages/{id}/annotation/episodes/{episode}/submit",
         {{"id", "p"}, {"episode", "0"}},
         R"({"lease_token":"t","draft_revision":0,"base_episode_published_version":0})", true,
         "annotationSubmit"},
        {"GET", "GET /v1/packages/{id}/annotation/episodes", {{"id", "p"}}, "", false,
         "annotationListEpisodes"},
        {"POST", "POST /v1/packages/{id}/annotation/episodes/{episode}/reviews",
         {{"id", "p"}, {"episode", "0"}}, R"({"lease_token":"t"})", true, "annotationPutReview"},
        {"GET", "GET /v1/packages/{id}/annotation/episodes/{episode}/reviews",
         {{"id", "p"}, {"episode", "0"}}, "", false, "annotationListReviews"},
        {"GET",
         "GET /v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}",
         {{"preview", "pv"}, {"version", "1"}, {"episode", "0"}, {"camera", "cam"}}, "", false,
         "annotationReadPreview"},
        {"GET", "GET /v1/admin/tokens", {}, "", false, "adminListTokens"},
        {"POST", "POST /v1/admin/tokens", {},
         R"({"project_id":")" + kId32 + R"(","token":"t"})", true, "adminIssueToken"},
        {"DELETE", "DELETE /v1/admin/tokens/{digest}", {{"digest", "d"}}, "", true, "adminRevokeToken"},
        {"POST", "POST /v1/admin/tokens/revoke-all", {}, R"({"project_id":")" + kId32 + R"("})", true,
         "adminRevokeAllTokens"},
        {"GET", "GET /v1/admin/users", {}, "", false, "adminListUsers"},
        {"POST", "POST /v1/admin/users", {}, R"({"username":"u","password":"p"})", true,
         "adminCreateUser"},
        {"PATCH", "PATCH /v1/admin/users/{id}", {{"id", "u"}}, R"({"disabled":true})", true,
         "adminSetUserDisabled"},
        {"PUT", "PUT /v1/admin/users/{id}/projects/{pid}", {{"id", "u"}, {"pid", "p"}},
         R"({"can_write":true})", true, "adminSetUserProject"},
        {"DELETE", "DELETE /v1/admin/users/{id}/projects/{pid}", {{"id", "u"}, {"pid", "p"}}, "",
         true, "adminRevokeUserProject"},
        {"POST", "POST /v1/admin/users/{id}/revoke-sessions", {{"id", "u"}}, "", true,
         "adminRevokeUserSessions"},
        {"GET", "GET /v1/admin/features", {}, "", false, "adminFeatureFlags"},
        {"POST", "POST /v1/admin/features/safe-blob-gc", {}, "", true, "adminEnableSafeBlobGc"},
        {"POST", "POST /v1/admin/features/chunkref-index", {}, "", true, "adminEnableChunkRefIndex"},
        {"POST", "POST /v1/admin/features/conversion-cancel-resolution", {}, "", true,
         "adminEnableConversionCancelResolution"},
        {"POST", "POST /v1/admin/features/admin-result-v1", {}, "", true, "adminEnableAdminResultV1"},
        {"POST", "POST /v1/admin/features/resumable-upload-assembly", {}, "", true,
         "adminEnableResumableUploadAssembly"},
        {"POST", "POST /v1/admin/features/credential-order-v1", {}, "", true,
         "adminEnableCredentialOrderV1"},
        // 质量工作流 / 训练交付族：统一走 workflowRequest，按 operation 区分调用名。
        {"GET", "GET /v1/quality/capability", {}, "", false, "workflow:capability"},
        {"GET", "GET /v1/quality/episodes", {}, "", false, "workflow:list"},
        {"GET", "GET /v1/quality/packages/{id}/episodes/{episode}", {{"id", "p"}, {"episode", "0"}},
         "", false, "workflow:get"},
        {"GET", "GET /v1/quality/packages/{id}/episodes/{episode}/history",
         {{"id", "p"}, {"episode", "0"}}, "", false, "workflow:history"},
        {"GET", "GET /v1/quality/packages/{id}/episodes/{episode}/issues",
         {{"id", "p"}, {"episode", "0"}}, "", false, "workflow:issues"},
        {"POST", "POST /v1/quality/packages/{id}/episodes/{episode}/actions/{action}",
         {{"id", "p"}, {"episode", "0"}, {"action", "review"}}, R"({"reason":"ok"})", true,
         "workflow:review"},
        {"GET", "GET /v1/training/episodes", {}, "", false, "workflow:training-list"},
        {"GET", "GET /v1/training/snapshots", {}, "", false, "workflow:snapshot-list"},
        {"POST", "POST /v1/training/snapshots", {}, R"({"name":"s1"})", true,
         "workflow:snapshot-create"},
        {"GET", "GET /v1/training/snapshots/{id}/export", {{"id", "snap1"}}, "", false,
         "workflow:snapshot-export"},
        {"GET", "GET /v1/training/snapshots/{id}", {{"id", "snap1"}}, "", false,
         "workflow:snapshot-get"},
        {"POST", "POST /v1/training/snapshots/{id}/{action}", {{"id", "snap1"}, {"action", "freeze"}},
         R"({"reason":"r"})", true, "workflow:snapshot-freeze"},
        {"GET", "GET /v1/admin/users/{id}/projects", {{"id", "user1"}}, "", false,
         "workflow:user-projects"},
        {"POST", "POST /v1/admin/features/quality-workflow", {}, R"({"enabled":true})", true,
         "workflow:enable"},
        {"POST", "POST /v1/admin/quality/backfill", {}, "", true, "workflow:backfill"},
        {"POST", "POST /v1/admin/quality/config", {}, R"({"auto_quarantine":false})", true,
         "workflow:config-update"},
        // 项目质量配置与激活（cv=10）：写走 workflowRequest，读返回单对象或列表。
        {"POST", "POST /v1/admin/quality/project-configs", {}, R"({"config":{}})", true,
         "workflow:project-config-create"},
        {"GET", "GET /v1/admin/quality/project-configs", {}, "", false,
         "workflow:project-config-list"},
        {"GET", "GET /v1/admin/quality/project-configs/{config_id}", {{"config_id", "cfg1"}}, "",
         false, "workflow:project-config-get"},
        {"POST", "POST /v1/admin/quality/activation", {},
         R"({"expected_revision":0,"enabled":false})", true, "workflow:activation-set"},
        {"GET", "GET /v1/admin/quality/activation", {}, "", false, "workflow:activation-get"},
    };

    Harness harness;
    for (const auto &testCase : vCases) {
        harness.m_pFake->resetCalls();
        auto ctxRequest = makeCtx(testCase.m_strMethod, testCase.m_strRoute);
        for (const auto &[strKey, strValue] : testCase.m_vParams) {
            setParam(ctxRequest, strKey, strValue);
        }
        if (!testCase.m_strBody.empty()) {
            setBody(ctxRequest, testCase.m_strBody);
        }
        if (testCase.m_bIdem) {
            setHeader(ctxRequest, "idempotency-key", "idem-dispatch");
        }
        // 管理写端点需要管理员会话上下文（受信构造读取 m_infoSession）。
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        bool bThrew = false;
        try {
            harness.m_upGateway->handle(ctxRequest);
        } catch (const sp::Error &errThrown) {
            bThrew = true;
            std::cout << "FAIL  路由分派 " << testCase.m_strRoute << " 抛出 " << errThrown.m_nStatus
                      << "/" << errThrown.m_strCode << "\n";
            ++g_nFailures;
        }
        ++g_nChecks;
        check(!bThrew && harness.m_pFake->lastCall() == testCase.m_strExpect,
              "路由 " + testCase.m_strRoute + " 分派到 " + testCase.m_strExpect);
    }
    note("路由分派全景覆盖 " + std::to_string(vCases.size()) + " 条路由（uploads/blobs/packages/"
         "conversions/annotations/admin/quality+training workflow）");
}

// ---- 质量工作流 / 训练交付路由的翻译细节 ----
void testWorkflowRouteTranslation() {
    // 列表筛选：state/cursor/limit 透传，mine/unassigned 只接受 true|false。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/quality/episodes");
        setQuery(ctxRequest, "state=RETURNED&mine=true&unassigned=false&limit=7&cursor=abc");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        const Json &jsInput = harness.m_pFake->m_jsWorkflowInput;
        check(harness.m_pFake->m_strWorkflowOperation == "list", "quality/episodes 操作为 list");
        check(jsInput.value("state", "") == "RETURNED", "state 筛选透传");
        check(jsInput.value("mine", false) == true, "mine=true 翻译为布尔真");
        check(jsInput.value("unassigned", true) == false, "unassigned=false 翻译为布尔假");
        check(jsInput.value("limit", 0) == 7, "limit 翻译");
        check(jsInput.value("cursor", "") == "abc", "cursor 翻译");
        check(harness.m_pFake->m_strWorkflowProject == "proj1"
                  && harness.m_pFake->m_strWorkflowUser == "admin1",
              "项目与会话身份透传给 workflowRequest");
        for (const std::string strBad : {"mine=maybe", "unassigned=1"}) {
            Harness harnessBad;
            auto ctxBad = makeCtx("GET", "GET /v1/quality/episodes");
            setQuery(ctxBad, strBad);
            ctxBad.m_bWebSession = true;
            ctxBad.m_infoSession.m_bAdmin = true;
            ctxBad.m_infoSession.m_strUserId = "admin1";
            harnessBad.m_upGateway->handle(ctxBad);
            checkResponseError(ctxBad, 400, "invalid_request",
                               "非法布尔筛选 " + strBad + " -> 400");
        }
    }

    // 问题分页：qc_ref 从 URL 编码 JSON 解析为对象，cursor 与 limit 原样翻译。
    {
        Harness harness;
        auto ctxRequest = makeCtx(
            "GET", "GET /v1/quality/packages/{id}/episodes/{episode}/issues");
        setParam(ctxRequest, "id", kId32);
        setParam(ctxRequest, "episode", "0");
        // {"package_id":"qc1","version":2,"report_sha256":"..."}
        setQuery(ctxRequest,
                 "qc_ref=%7B%22package_id%22%3A%22qc1%22%2C%22version%22%3A2%7D"
                 "&cursor=cur-1&limit=25");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        const Json &jsInput = harness.m_pFake->m_jsWorkflowInput;
        check(harness.m_pFake->m_strWorkflowOperation == "issues", "问题分页操作为 issues");
        check(jsInput.value("package_id", "") == kId32 &&
                  jsInput.value("episode_index", uint64_t{1}) == 0,
              "问题分页路径参数注入");
        check(jsInput.value("qc_ref", Json::object()).value("package_id", "") == "qc1" &&
                  jsInput.value("qc_ref", Json::object()).value("version", 0) == 2,
              "qc_ref 从 URL 编码 JSON 翻译为对象");
        check(jsInput.value("cursor", "") == "cur-1" && jsInput.value("limit", 0) == 25,
              "问题分页 cursor/limit 翻译");
        // 紧凑身份：64 位十六进制报告摘要不再要求客户端编码整个 qc_ref 对象。
        {
            Harness compact;
            auto ctxCompact = makeCtx(
                "GET", "GET /v1/quality/packages/{id}/episodes/{episode}/issues");
            setParam(ctxCompact, "id", kId32);
            setParam(ctxCompact, "episode", "0");
            const std::string strSha(64, 'a');
            setQuery(ctxCompact, "qc_ref=" + strSha);
            ctxCompact.m_bWebSession = true;
            ctxCompact.m_infoSession.m_bAdmin = true;
            ctxCompact.m_infoSession.m_strUserId = "admin1";
            compact.m_upGateway->handle(ctxCompact);
            check(compact.m_pFake->m_jsWorkflowInput.value("qc_ref", Json::object()) ==
                      Json{{"report_sha256", strSha}},
                  "qc_ref 接受 64 位报告摘要并翻译为对象");
        }
        // 非法 qc_ref / 越界 limit：网关直接 400，不进引擎。
        for (const std::string &strBadQuery :
             std::vector<std::string>{"qc_ref=not-json", "qc_ref=%5B1%5D",
                                      "qc_ref=%7B%7D&limit=201"}) {
            Harness harnessBad;
            auto ctxBad = makeCtx(
                "GET", "GET /v1/quality/packages/{id}/episodes/{episode}/issues");
            setParam(ctxBad, "id", kId32);
            setParam(ctxBad, "episode", "0");
            setQuery(ctxBad, strBadQuery);
            ctxBad.m_bWebSession = true;
            ctxBad.m_infoSession.m_bAdmin = true;
            ctxBad.m_infoSession.m_strUserId = "admin1";
            harnessBad.m_upGateway->handle(ctxBad);
            checkResponseError(ctxBad, 400, "invalid_request",
                               "非法问题分页查询 " + strBadQuery + " -> 400");
        }
    }

    // 单集动作：路径参数注入 package_id/episode_index，正文与幂等键透传。
    {
        Harness harness;
        auto ctxRequest = makeCtx(
            "POST", "POST /v1/quality/packages/{id}/episodes/{episode}/actions/{action}");
        setParam(ctxRequest, "id", kId32);
        setParam(ctxRequest, "episode", "3");
        setParam(ctxRequest, "action", "rework");
        setBody(ctxRequest, R"({"reason":"补帧","comment":"c"})");
        setHeader(ctxRequest, "idempotency-key", "wk-key-1");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        const Json &jsInput = harness.m_pFake->m_jsWorkflowInput;
        check(harness.m_pFake->m_strWorkflowOperation == "rework", "actions/{action} 取动作名");
        check(jsInput.value("package_id", "") == kId32, "package_id 从路径注入");
        check(jsInput.value("episode_index", 999) == 3, "episode_index 从路径注入");
        check(jsInput.value("reason", "") == "补帧", "正文字段透传");
        check(harness.m_pFake->m_strWorkflowIdemKey == "wk-key-1", "幂等键透传");

        // 写操作缺幂等键 -> 400 invalid_request（写路径必须可重放）。
        Harness harnessNoKey;
        auto ctxNoKey = makeCtx(
            "POST", "POST /v1/quality/packages/{id}/episodes/{episode}/actions/{action}");
        setParam(ctxNoKey, "id", kId32);
        setParam(ctxNoKey, "episode", "3");
        setParam(ctxNoKey, "action", "review");
        ctxNoKey.m_bWebSession = true;
        ctxNoKey.m_infoSession.m_bAdmin = true;
        ctxNoKey.m_infoSession.m_strUserId = "admin1";
        harnessNoKey.m_upGateway->handle(ctxNoKey);
        checkResponseError(ctxNoKey, 400, "invalid_request",
                           "quality 写操作缺幂等键 -> 400");
    }

    // 快照动作：snapshot_id 从路径注入，动作映射为 snapshot-<action>。
    {
        Harness harness;
        auto ctxRequest = makeCtx("POST", "POST /v1/training/snapshots/{id}/{action}");
        setParam(ctxRequest, "id", "snap-7");
        setParam(ctxRequest, "action", "withdraw");
        setBody(ctxRequest, R"({"reason":"停用"})");
        setHeader(ctxRequest, "idempotency-key", "wk-key-2");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strWorkflowOperation == "snapshot-withdraw",
              "快照动作映射为 snapshot-withdraw");
        check(harness.m_pFake->m_jsWorkflowInput.value("snapshot_id", "") == "snap-7",
              "snapshot_id 从路径注入");

        // 导出为 GET：不带幂等键也能走。
        Harness harnessExport;
        auto ctxExport = makeCtx("GET", "GET /v1/training/snapshots/{id}/export");
        setParam(ctxExport, "id", "snap-7");
        ctxExport.m_bWebSession = true;
        ctxExport.m_infoSession.m_bAdmin = true;
        ctxExport.m_infoSession.m_strUserId = "admin1";
        harnessExport.m_upGateway->handle(ctxExport);
        check(harnessExport.m_pFake->m_strWorkflowOperation == "snapshot-export",
              "导出路由映射为 snapshot-export");
        check(harnessExport.m_pFake->m_strWorkflowIdemKey.empty(), "GET 导出不要求幂等键");
    }

    // user-projects：用户 id 从路径注入正文。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/admin/users/{id}/projects");
        setParam(ctxRequest, "id", "user-9");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strWorkflowOperation == "user-projects",
              "用户项目路由映射为 user-projects");
        check(harness.m_pFake->m_jsWorkflowInput.value("user_id", "") == "user-9",
              "user_id 从路径注入");
    }

    // 项目质量配置与激活（cv=10）：config_id 从路径注入，列表透传 limit/cursor。
    {
        Harness harness;
        auto ctxRequest = makeCtx("GET", "GET /v1/admin/quality/project-configs/{config_id}");
        setParam(ctxRequest, "config_id", "cfg-9");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strWorkflowOperation == "project-config-get",
              "指定配置路由映射为 project-config-get");
        check(harness.m_pFake->m_jsWorkflowInput.value("config_id", "") == "cfg-9",
              "config_id 从路径注入");
        check(harness.m_pFake->m_strWorkflowIdemKey.empty(), "GET 配置不要求幂等键");

        Harness harnessList;
        auto ctxList = makeCtx("GET", "GET /v1/admin/quality/project-configs");
        setQuery(ctxList, "limit=10&cursor=cfg-1");
        ctxList.m_bWebSession = true;
        ctxList.m_infoSession.m_bAdmin = true;
        ctxList.m_infoSession.m_strUserId = "admin1";
        harnessList.m_upGateway->handle(ctxList);
        check(harnessList.m_pFake->m_strWorkflowOperation == "project-config-list",
              "配置列表路由映射为 project-config-list");
        check(harnessList.m_pFake->m_jsWorkflowInput.value("limit", 0) == 10 &&
                  harnessList.m_pFake->m_jsWorkflowInput.value("cursor", "") == "cfg-1",
              "配置列表透传 limit/cursor");

        Harness harnessActivate;
        auto ctxActivate = makeCtx("POST", "POST /v1/admin/quality/activation");
        setBody(ctxActivate,
                R"({"expected_revision":2,"enabled":true,"config_id":"cfg-9","config_digest":"d9"})");
        setHeader(ctxActivate, "idempotency-key", "wk-key-qc-act");
        ctxActivate.m_bWebSession = true;
        ctxActivate.m_infoSession.m_bAdmin = true;
        ctxActivate.m_infoSession.m_strUserId = "admin1";
        harnessActivate.m_upGateway->handle(ctxActivate);
        check(harnessActivate.m_pFake->m_strWorkflowOperation == "activation-set",
              "激活写路由映射为 activation-set");
        check(harnessActivate.m_pFake->m_jsWorkflowInput.value("expected_revision", 0) == 2 &&
                  harnessActivate.m_pFake->m_jsWorkflowInput.value("enabled", false),
              "激活正文逐项透传");
    }

    // EngineResult 状态透传：workflow 的 409/503 原样到达 HTTP（网关不重映射业务码）。
    {
        Harness harness;
        harness.m_pFake->setResult("workflow:enable",
                                   errResult(503, "cluster_version_too_old", "版本过低"));
        auto ctxRequest = makeCtx("POST", "POST /v1/admin/features/quality-workflow");
        setBody(ctxRequest, R"({"enabled":true})");
        setHeader(ctxRequest, "idempotency-key", "wk-key-3");
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 503, "cluster_version_too_old",
                           "workflow 503 cluster_version_too_old 逐字透传");
    }
}

}  // namespace

void testUploadOptions() {
    Harness harness;
    auto ctx = makeCtx("GET", "GET /v1/uploads/options");
    harness.m_upGateway->handle(ctx);
    check(ctx.m_resResponse.m_nStatus == 200, "分片配置可读取");
    const Json js = sp::parseJsonStrict(ctx.m_resResponse.m_strBody);
    check(js.at("part_size").get<uint64_t>() == harness.m_config.m_u64PartSize,
          "分片配置返回服务实际配置值");
    check(!harness.m_pFake->called("createUpload"), "读取配置不创建会话");
}

// 上传记录列表与 filename 的翻译：查询参数逐项透传；POST 的可选 filename 原样交给
// 引擎（空 / 缺失都合法），网关不自行改写或补默认值。
void testUploadListingAndFilename() {
    Harness harnessList;
    harnessList.m_pFake->setResult(
        "listUploads",
        EngineResult{200, Json{{"items", Json::array()}, {"next_cursor", "u-next"}}});
    auto ctxList = makeCtx("GET", "GET /v1/uploads");
    setQuery(ctxList, "limit=7&cursor=u1&state=COMPLETE");
    harnessList.m_upGateway->handle(ctxList);
    check(harnessList.m_pFake->m_nListUploadsLimit == 7, "uploads 列表 limit 透传");
    check(harnessList.m_pFake->m_strListUploadsCursor == "u1", "uploads 列表 cursor 透传");
    check(harnessList.m_pFake->m_strListUploadsState == "COMPLETE", "uploads 列表 state 透传");
    check(sp::parseJsonStrict(ctxList.m_resResponse.m_strBody).value("next_cursor", "") ==
              "u-next",
          "uploads 列表 next_cursor 透传");

    Harness harnessCreate;
    auto ctxCreate = makeCtx("POST", "POST /v1/uploads");
    setHeader(ctxCreate, "idempotency-key", "idem-upload-name");
    setBody(ctxCreate, R"({"size":5,"sha256":")" + kSha64 + R"(","filename":"episode.mcap"})");
    harnessCreate.m_upGateway->handle(ctxCreate);
    check(harnessCreate.m_pFake->m_strCreateUploadFilename == "episode.mcap",
          "可选 filename 透传给引擎");

    Harness harnessNoName;
    auto ctxNoName = makeCtx("POST", "POST /v1/uploads");
    setHeader(ctxNoName, "idempotency-key", "idem-upload-noname");
    setBody(ctxNoName, R"({"size":5,"sha256":")" + kSha64 + R"("})");
    harnessNoName.m_upGateway->handle(ctxNoName);
    check(harnessNoName.m_pFake->m_strCreateUploadFilename.empty(),
          "缺省 filename 以空串交给引擎（旧客户端兼容）");
}

void testActiveLearningRoutes() {
    auto makeReadCtx = [](const std::string &strRoute) {
        auto ctxRequest = makeCtx("GET", strRoute);
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_strProjectId = "proj1";
        ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.read"});
        return ctxRequest;
    };
    const std::string strInspectRoute = "GET /v1/active-learning/feedback/inspect";
    const std::string strValidQuery =
        "package_id=" + kId32 + "&version=2&manifest_digest=" + kSha64 +
        "&path=feedback%2Fevaluation-feedback.json&sha256=" + kSha64;

    // 能力查询：项目取自认证上下文，不认识请求参数覆盖。
    {
        Harness harness;
        auto ctxRequest = makeReadCtx("GET /v1/active-learning/capability");
        harness.m_upGateway->handle(ctxRequest);
        check(ctxRequest.m_resResponse.m_nStatus == 200,
              "主动学习能力查询 -> 200");
        check(harness.m_pFake->called("activeLearningCapability"),
              "主动学习能力查询分派到引擎");
        check(harness.m_pFake->m_strActiveLearningProject == "proj1",
              "主动学习能力查询项目取自认证上下文");
    }

    // 检查端点：五项查询参数严格翻译，路径只解码一次并按原始相对值交给引擎。
    {
        Harness harness;
        auto ctxRequest = makeReadCtx(strInspectRoute);
        setQuery(ctxRequest, strValidQuery);
        harness.m_upGateway->handle(ctxRequest);
        check(ctxRequest.m_resResponse.m_nStatus == 200,
              "反馈检查合法请求 -> 200");
        check(harness.m_pFake->called("inspectActiveLearningFeedback"),
              "反馈检查分派到引擎");
        check(harness.m_pFake->m_strActiveLearningProject == "proj1",
              "反馈检查项目取自认证上下文");
        check(harness.m_pFake->m_strInspectPackageId == kId32 &&
                  harness.m_pFake->m_nInspectVersion == 2 &&
                  harness.m_pFake->m_strInspectManifestDigest == kSha64 &&
                  harness.m_pFake->m_strInspectPath == "feedback/evaluation-feedback.json" &&
                  harness.m_pFake->m_strInspectSha256 == kSha64,
              "反馈检查五项查询参数逐字透传");
    }

    // 缺参、重复、未知参数、请求体：全部 400 invalid_request，且不调用引擎。
    {
        Harness harness;
        auto ctxRequest = makeReadCtx(strInspectRoute);
        setQuery(ctxRequest, "package_id=" + kId32 + "&version=2&manifest_digest=" + kSha64 +
                                 "&path=feedback%2Ff.json");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "反馈检查缺 sha256 -> 400");
        check(!harness.m_pFake->called("inspectActiveLearningFeedback"),
              "反馈检查缺参不调用引擎");
    }
    {
        Harness harness;
        auto ctxRequest = makeReadCtx(strInspectRoute);
        setQuery(ctxRequest, strValidQuery + "&sha256=" + kSha64);
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "反馈检查重复 sha256 -> 400");
    }
    {
        Harness harness;
        auto ctxRequest = makeReadCtx(strInspectRoute);
        setQuery(ctxRequest, strValidQuery + "&latest=1");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "反馈检查未知参数 latest -> 400");
    }
    {
        Harness harness;
        auto ctxRequest = makeReadCtx(strInspectRoute);
        setQuery(ctxRequest, strValidQuery);
        setBody(ctxRequest, "{}");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "反馈检查 GET 带正文 -> 400");
    }
    {
        Harness harness;
        auto ctxRequest = makeReadCtx(strInspectRoute);
        setQuery(ctxRequest, strValidQuery);
        setBody(ctxRequest, "{}");
        ctxRequest.m_request.m_bHasBody = true;
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "反馈检查 GET 携带 Content-Length -> 400");
    }

    // 项目与权限：无当前项目 403 project_required；无 data.read 403 forbidden。
    {
        Harness harness;
        auto ctxRequest = makeReadCtx(strInspectRoute);
        ctxRequest.m_strProjectId.clear();
        setQuery(ctxRequest, strValidQuery);
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 403, "project_required",
                            "反馈检查无当前项目 -> 403 project_required");
    }
    {
        Harness harness;
        auto ctxRequest = makeReadCtx(strInspectRoute);
        ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.manage"});
        setQuery(ctxRequest, strValidQuery);
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 403, "forbidden",
                            "反馈检查无 data.read -> 403 forbidden");
    }
}

namespace {

// 只实现 IActiveLearningStore 的默认方法，用于验证"后端未实现工作流"的固定 503。
class DefaultActiveLearningStore final : public sp::engine::IActiveLearningStore {};

sp::RequestContext makeActiveLearningCtx(const std::string &strMethod,
                                         const std::string &strRoute, bool bWrite) {
    auto ctxRequest = makeCtx(strMethod, strRoute);
    ctxRequest.m_bWebSession = true;
    ctxRequest.m_infoSession.m_strProjectId = "proj1";
    ctxRequest.m_infoSession.m_strUserId = "user1";
    ctxRequest.m_infoSession.m_strDigest = std::string(64, 'c');
    ctxRequest.m_infoSession.m_jsPermissions =
        bWrite ? Json::array({"data.manage", "data.read"}) : Json::array({"data.read"});
    ctxRequest.m_infoSession.m_bCanWrite = true;
    ctxRequest.m_bCanWrite = true;
    return ctxRequest;
}

std::string activeLearningArtifactBody(const std::string &strReason) {
    return std::string(R"({"artifact":{"package_id":")") + kId32 +
           R"(","version":2,"manifest_digest":")" + kSha64 +
           R"(","path":"feedback/evaluation-feedback.json","sha256":")" + kSha64 +
           R"("},"review_reason":")" + strReason + R"("})";
}

// 主动学习人工工作流的协议翻译：固定操作名、路径 plan_id、规范化 limit/cursor/revision、
// 严格对象正文与身份覆盖拒绝、写权限与幂等键、读接口无正文。FakeEngine 只记录入参，
// 不连接任何存储后端。
void testActiveLearningWorkflowRoutes() {
    // 后端未覆盖默认实现时必须 503，不能伪装成功或返回空对象。
    {
        DefaultActiveLearningStore store;
        const EngineResult result = store.activeLearningRequest(
            "proj1", "user1", std::string(64, 'c'), "feedback-list", Json::object(), "");
        check(result.m_nStatus == 503, "主动学习默认实现 -> 503");
        check(result.m_jsBody.at("error").value("code", "") == "service_unavailable",
              "主动学习默认实现错误码 service_unavailable");
        check(result.m_jsBody.at("error")
                  .at("details")
                  .value("reason", "") == "active_learning_workflow_unavailable",
              "主动学习默认实现给出未启用原因");
    }

    // feedback-register：artifact 固定五项与 review_reason 逐字翻译，项目/用户/会话/幂等键
    // 全部来自受信入口。
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "POST", "POST /v1/active-learning/feedback", true);
        setBody(ctxRequest, activeLearningArtifactBody("人工核对通过"));
        setHeader(ctxRequest, "idempotency-key", "al-key-1");
        harness.m_upGateway->handle(ctxRequest);
        check(ctxRequest.m_resResponse.m_nStatus == 200, "feedback-register -> 200");
        check(harness.m_pFake->m_strActiveLearningOperation == "feedback-register",
              "feedback POST 映射为 feedback-register");
        check(harness.m_pFake->m_strActiveLearningProject == "proj1" &&
                  harness.m_pFake->m_strActiveLearningUser == "user1" &&
                  harness.m_pFake->m_strActiveLearningSession == std::string(64, 'c'),
              "反馈登记项目/用户/会话取自认证上下文");
        check(harness.m_pFake->m_strActiveLearningIdemKey == "al-key-1",
              "反馈登记幂等键透传");
        const Json &jsInput = harness.m_pFake->m_jsActiveLearningInput;
        check(jsInput.at("artifact").at("package_id") == kId32 &&
                  jsInput.at("artifact").at("version").get<uint64_t>() == 2 &&
                  jsInput.at("artifact").at("manifest_digest") == kSha64 &&
                  jsInput.at("artifact").at("path") == "feedback/evaluation-feedback.json" &&
                  jsInput.at("artifact").at("sha256") == kSha64,
              "artifact 五项固定字段逐字透传");
        check(jsInput.at("review_reason") == "人工核对通过", "review_reason 透传");
        check(!jsInput.contains("plan_id"), "非 plan 路由不注入 plan_id");
    }

    // inventory-freeze：与反馈登记同形状，操作名按路由固定。
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "POST", "POST /v1/active-learning/inventories", true);
        setBody(ctxRequest, activeLearningArtifactBody("冻结库存"));
        setHeader(ctxRequest, "idempotency-key", "al-inv-1");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "inventory-freeze",
              "库存 POST 映射为 inventory-freeze");
        check(harness.m_pFake->m_jsActiveLearningInput.at("artifact").at("path") ==
                  "feedback/evaluation-feedback.json",
              "库存 artifact 透传");
    }

    // plan-create：expected_revision 必须为 0；固定四字段，列表有界。
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("POST", "POST /v1/active-learning/plans", true);
        setBody(ctxRequest,
                R"({"expected_revision":0,"inventory_id":"inv-1",)"
                R"("feedback_refs":[{"feedback_id":")" +
                    kId32 +
                    R"(","revision":1}],"groups":[{"task_id":"t1","scene_id":"s1"}]})");
        setHeader(ctxRequest, "idempotency-key", "al-plan-create");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "plan-create",
              "计划 POST 映射为 plan-create");
        check(harness.m_pFake->m_jsActiveLearningInput.at("expected_revision")
                      .get<uint64_t>() == 0 &&
                  harness.m_pFake->m_jsActiveLearningInput.at("inventory_id") == "inv-1",
              "计划创建 expected_revision/inventory_id 透传");
        check(harness.m_pFake->m_jsActiveLearningInput.at("feedback_refs").size() == 1 &&
                  harness.m_pFake->m_jsActiveLearningInput.at("groups").size() == 1,
              "计划创建反馈引用与分组透传");
    }

    // plan-revise / confirm / cancel / record：plan_id 只从路径注入，正文不得覆盖。
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "POST", "POST /v1/active-learning/plans/{plan_id}/revisions", true);
        setParam(ctxRequest, "plan_id", "plan-7");
        setBody(ctxRequest,
                R"({"expected_revision":2,"change_reason":"补分组","groups":[{"task_id":"t1"}]})");
        setHeader(ctxRequest, "idempotency-key", "al-revise");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "plan-revise",
              "计划修订映射为 plan-revise");
        check(harness.m_pFake->m_jsActiveLearningInput.at("plan_id") == "plan-7",
              "plan-revise 从路径注入 plan_id");
        check(harness.m_pFake->m_jsActiveLearningInput.at("expected_revision")
                      .get<uint64_t>() == 2 &&
                  harness.m_pFake->m_jsActiveLearningInput.at("change_reason") == "补分组",
              "计划修订版本与原因透传");
    }
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "POST", "POST /v1/active-learning/plans/{plan_id}/confirm", true);
        setParam(ctxRequest, "plan_id", "plan-7");
        setBody(ctxRequest, R"({"expected_revision":2,"reason":"人工确认"})");
        setHeader(ctxRequest, "idempotency-key", "al-confirm");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "plan-confirm" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("plan_id") == "plan-7" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("reason") == "人工确认",
              "计划确认映射与参数透传");
    }
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "POST", "POST /v1/active-learning/plans/{plan_id}/cancel", true);
        setParam(ctxRequest, "plan_id", "plan-7");
        setBody(ctxRequest, R"({"expected_revision":3,"reason":"取消"})");
        setHeader(ctxRequest, "idempotency-key", "al-cancel");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "plan-cancel" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("plan_id") == "plan-7",
              "计划取消映射与路径 plan_id 透传");
    }
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "POST", "POST /v1/active-learning/plans/{plan_id}/records", true);
        setParam(ctxRequest, "plan_id", "plan-7");
        setBody(ctxRequest,
                R"({"expected_revision":3,"kind":"handover","reason":"交接",)"
                R"("handover":{"recipient":"ops","work_type":"annotation"},)"
                R"("declared":{"accepted":2}})");
        setHeader(ctxRequest, "idempotency-key", "al-record");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "plan-record",
              "计划记录映射为 plan-record");
        check(harness.m_pFake->m_jsActiveLearningInput.at("kind") == "handover" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("plan_id") == "plan-7" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("handover").at("recipient") ==
                      "ops",
              "计划记录 kind/plan_id/交接内容透传");
        check(harness.m_pFake->m_jsActiveLearningInput.at("declared").at("accepted")
                      .get<int>() == 2,
              "执行方声明只作为审计字段透传");
    }

    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "POST", "POST /v1/active-learning/plans/{plan_id}/records", true);
        setParam(ctxRequest, "plan_id", "plan-7");
        setBody(ctxRequest, R"({"expected_revision":3,"kind":"recollection_recheck","record_seq":5,"reason":"审核变化"})");
        setHeader(ctxRequest, "idempotency-key", "al-recheck");
        harness.m_upGateway->handle(ctxRequest);
        const Json &jsInput = harness.m_pFake->m_jsActiveLearningInput;
        check(harness.m_pFake->m_strActiveLearningOperation == "recollection-recheck" &&
                  jsInput.value("plan_id", "") == "plan-7" &&
                  jsInput.value("expected_revision", 0) == 3 && jsInput.value("record_seq", 0) == 5 &&
                  harness.m_pFake->m_strActiveLearningIdemKey == "al-recheck",
              "复采复核绑定路径计划、原交付序号、确认版本与幂等键");
    }

    // 列表：limit 缺省 50、范围 1..200；cursor 仅在有值时出现。
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("GET", "GET /v1/active-learning/feedback", false);
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "feedback-list",
              "反馈 GET 映射为 feedback-list");
        check(harness.m_pFake->m_jsActiveLearningInput.at("limit").get<int>() == 50 &&
                  !harness.m_pFake->m_jsActiveLearningInput.contains("cursor"),
              "反馈列表缺省 limit=50 且无 cursor");
        check(harness.m_pFake->m_strActiveLearningIdemKey.empty(),
              "读接口不要求幂等键");
        check(harness.m_pFake->m_strActiveLearningUser == "user1",
              "读接口把会话用户交给引擎做可见性判定");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("GET", "GET /v1/active-learning/feedback", false);
        setQuery(ctxRequest, "limit=200&cursor=abc");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_jsActiveLearningInput.at("limit").get<int>() == 200 &&
                  harness.m_pFake->m_jsActiveLearningInput.at("cursor") == "abc",
              "反馈列表 limit/cursor 规范化透传");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("GET", "GET /v1/active-learning/inventories", false);
        setQuery(ctxRequest, "limit=10");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "inventory-list" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("limit").get<int>() == 10,
              "库存列表映射与 limit 透传");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("GET", "GET /v1/active-learning/plans", false);
        setQuery(ctxRequest, "limit=10&cursor=c1");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "plan-list" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("cursor") == "c1",
              "计划列表映射与 cursor 透传");
    }

    // 详情与导出：plan_id 来自路径，revision 可选/必填；导出响应头原样透传。
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "GET", "GET /v1/active-learning/plans/{plan_id}", false);
        setParam(ctxRequest, "plan_id", "plan-7");
        setQuery(ctxRequest, "revision=3");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "plan-get" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("plan_id") == "plan-7" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("revision").get<uint64_t>() == 3,
              "计划详情映射与 revision 透传");
    }
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "GET", "GET /v1/active-learning/plans/{plan_id}", false);
        setParam(ctxRequest, "plan_id", "plan-7");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_jsActiveLearningInput.at("plan_id") == "plan-7" &&
                  !harness.m_pFake->m_jsActiveLearningInput.contains("revision"),
              "计划详情未指定 revision 时不注入（引擎返回有权查看的最新版）");
    }
    {
        Harness harness;
        harness.m_pFake->setResult(
            "activeLearning:plan-export",
            EngineResult{200, Json{{"plan_id", "plan-7"}, {"revision", 2}}});
        auto ctxRequest = makeActiveLearningCtx(
            "GET", "GET /v1/active-learning/plans/{plan_id}/export", false);
        setParam(ctxRequest, "plan_id", "plan-7");
        setQuery(ctxRequest, "revision=2");
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->m_strActiveLearningOperation == "plan-export" &&
                  harness.m_pFake->m_jsActiveLearningInput.at("revision").get<uint64_t>() == 2,
              "计划导出映射与 revision 透传");
        check(sp::parseJsonStrict(ctxRequest.m_resResponse.m_strBody).value("plan_id", "") ==
                  "plan-7",
              "计划导出返回 JSON 原样写出");
    }

    // 查询噪声：未知键、重复键、越界 limit、过长 cursor、导出缺 revision 全部 400。
    {
        const std::vector<std::pair<std::string, std::string>> vCases = {
            {"limit=0", "列表 limit=0 -> 400"},
            {"limit=201", "列表 limit=201 -> 400"},
            {"limit=abc", "列表 limit 非数字 -> 400"},
            {"limit=10&limit=20", "列表 limit 重复 -> 400"},
            {"state=open", "列表未知查询参数 -> 400"},
            {"cursor=" + std::string(513, 'x'), "列表 cursor 过长 -> 400"}};
        for (const auto &[strQuery, strWhat] : vCases) {
            Harness harness;
            auto ctxRequest =
                makeActiveLearningCtx("GET", "GET /v1/active-learning/plans", false);
            setQuery(ctxRequest, strQuery);
            harness.m_upGateway->handle(ctxRequest);
            checkResponseError(ctxRequest, 400, "invalid_request", strWhat);
            check(harness.m_pFake->m_strActiveLearningOperation.empty(),
                  strWhat + "（不调用引擎）");
        }
    }
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "GET", "GET /v1/active-learning/plans/{plan_id}/export", false);
        setParam(ctxRequest, "plan_id", "plan-7");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "计划导出缺 revision -> 400");
    }
    {
        Harness harness;
        auto ctxRequest = makeActiveLearningCtx(
            "GET", "GET /v1/active-learning/plans/{plan_id}/export", false);
        setParam(ctxRequest, "plan_id", "plan-7");
        setQuery(ctxRequest, "revision=0");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "计划导出 revision=0 -> 400");
    }

    // 写请求体噪声：非对象、未知字段、身份覆盖、artifact 形状/路径、版本语义、缺证据、
    // 缺幂等键、查询参数、超长正文。全部在调用引擎前拒绝。
    {
        struct BodyCase {
            std::string m_strRoute;
            std::string m_strBody;
            std::string m_strHeaderKey;
            std::string m_strWhat;
            std::string m_strCode = "invalid_request";
        };
        const std::string strArtifactOpen =
            R"({"artifact":{"package_id":")" + kId32 +
            R"(","version":2,"manifest_digest":")" + kSha64 +
            R"(","path":"feedback/f.json","sha256":")" + kSha64 +
            R"("},"review_reason":"r)";
        const std::vector<BodyCase> vCases = {
            {"POST /v1/active-learning/feedback", "[]", "al-noise",
             "反馈正文为数组 -> 400"},
            {"POST /v1/active-learning/feedback",
             strArtifactOpen + R"(,"status":"confirmed"})", "al-noise",
             "反馈正文含状态覆盖 -> 400"},
            {"POST /v1/active-learning/feedback",
             strArtifactOpen + R"(,"project_id":")" + kId32 + R"("})", "al-noise",
             "反馈正文含项目覆盖 -> 400"},
            {"POST /v1/active-learning/feedback",
             strArtifactOpen + R"(,"artifact":{}})", "al-noise",
             "反馈正文重复 artifact -> 400"},
            {"POST /v1/active-learning/feedback",
             R"({"artifact":{"package_id":")" + kId32 +
                 R"(","version":2,"manifest_digest":")" + kSha64 +
                 R"(","path":"../escape","sha256":")" + kSha64 +
                 R"("},"review_reason":"r"})",
             "al-noise", "artifact 路径越界 -> 400", "invalid_path"},
            {"POST /v1/active-learning/feedback",
             R"({"artifact":{"package_id":")" + kId32 +
                 R"(","version":2,"manifest_digest":")" + kSha64 +
                 R"(","path":"feedback/f.json","sha256":")" + kSha64 +
                 R"(","extra":1},"review_reason":"r"})",
             "al-noise", "artifact 未知字段 -> 400"},
            {"POST /v1/active-learning/plans",
             R"({"expected_revision":1,"inventory_id":"inv-1","feedback_refs":[],"groups":[]})",
             "al-noise", "计划创建 expected_revision 非 0 -> 400"},
            {"POST /v1/active-learning/plans/{plan_id}/revisions",
             R"({"expected_revision":1,"change_reason":"无内容"})", "al-noise",
             "计划修订缺新内容 -> 400"},
            {"POST /v1/active-learning/plans/{plan_id}/records",
             R"({"expected_revision":1,"kind":"handover","reason":"缺证据"})", "al-noise",
             "计划记录缺固定证据 -> 400"},
            {"POST /v1/active-learning/plans/{plan_id}/revisions",
             R"({"expected_revision":1,"change_reason":"r","plan_id":"other"})", "al-noise",
             "正文覆盖路径 plan_id -> 400"},
            {"POST /v1/active-learning/feedback", "", "al-noise",
             "写操作缺正文 -> 400"},
            {"POST /v1/active-learning/feedback", strArtifactOpen + "}", "",
             "写操作缺幂等键 -> 400"}};
        for (const BodyCase &bodyCase : vCases) {
            Harness harness;
            auto ctxRequest =
                makeActiveLearningCtx("POST", bodyCase.m_strRoute, true);
            if (bodyCase.m_strRoute.find("{plan_id}") != std::string::npos) {
                setParam(ctxRequest, "plan_id", "plan-7");
            }
            if (!bodyCase.m_strBody.empty()) {
                setBody(ctxRequest, bodyCase.m_strBody);
            }
            if (!bodyCase.m_strHeaderKey.empty()) {
                setHeader(ctxRequest, "idempotency-key", bodyCase.m_strHeaderKey);
            }
            harness.m_upGateway->handle(ctxRequest);
            checkResponseError(ctxRequest, 400, bodyCase.m_strCode, bodyCase.m_strWhat);
            check(harness.m_pFake->m_strActiveLearningOperation.empty(),
                  bodyCase.m_strWhat + "（不调用引擎）");
        }
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("POST", "POST /v1/active-learning/feedback", true);
        setBody(ctxRequest, activeLearningArtifactBody("r"));
        setHeader(ctxRequest, "idempotency-key", "bad key");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "写操作幂等键格式非法 -> 400");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("POST", "POST /v1/active-learning/feedback", true);
        setBody(ctxRequest, activeLearningArtifactBody("r"));
        setHeader(ctxRequest, "idempotency-key", "al-query-noise");
        setQuery(ctxRequest, "project_id=" + kId32);
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "写操作携带查询参数 -> 400");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("POST", "POST /v1/active-learning/feedback", true);
        setBody(ctxRequest, activeLearningArtifactBody(std::string(300U * 1024U, 'a')));
        setHeader(ctxRequest, "idempotency-key", "al-huge");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request", "超长写正文 -> 400");
        const Json jsBody = sp::parseJsonStrict(ctxRequest.m_resResponse.m_strBody);
        check(jsBody.at("error").value("message", "").find("上限") != std::string::npos,
              "超长写正文以显式上限拒绝");
    }

    // 读接口不接受正文；写接口只接受用户会话、当前项目、写权限与 data.manage。
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("GET", "GET /v1/active-learning/feedback", false);
        setBody(ctxRequest, "{}");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                            "主动学习列表带正文 -> 400");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("GET", "GET /v1/active-learning/feedback", false);
        ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.manage"});
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 403, "forbidden",
                            "主动学习列表无 data.read -> 403");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("GET", "GET /v1/active-learning/feedback", false);
        ctxRequest.m_strProjectId.clear();
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 403, "project_required",
                            "主动学习列表无当前项目 -> 403");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("POST", "POST /v1/active-learning/feedback", true);
        ctxRequest.m_bWebSession = false;
        setBody(ctxRequest, activeLearningArtifactBody("r"));
        setHeader(ctxRequest, "idempotency-key", "al-no-session");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 401, "unauthorized",
                            "旧项目令牌执行工作流写入 -> 401");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("POST", "POST /v1/active-learning/feedback", true);
        ctxRequest.m_bCanWrite = false;
        ctxRequest.m_infoSession.m_bCanWrite = false;
        setBody(ctxRequest, activeLearningArtifactBody("r"));
        setHeader(ctxRequest, "idempotency-key", "al-read-only");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 403, "forbidden",
                            "只读会话执行工作流写入 -> 403");
        check(sp::parseJsonStrict(ctxRequest.m_resResponse.m_strBody)
                  .at("error")
                  .value("message", "")
                  .find("写权限") != std::string::npos,
              "只读写入以写权限错误拒绝");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("POST", "POST /v1/active-learning/feedback", true);
        ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.read"});
        setBody(ctxRequest, activeLearningArtifactBody("r"));
        setHeader(ctxRequest, "idempotency-key", "al-no-manage");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 403, "forbidden",
                            "缺少 data.manage 的执行工作流写入 -> 403");
    }
    {
        Harness harness;
        auto ctxRequest =
            makeActiveLearningCtx("POST", "POST /v1/active-learning/feedback", true);
        ctxRequest.m_strProjectId.clear();
        setBody(ctxRequest, activeLearningArtifactBody("r"));
        setHeader(ctxRequest, "idempotency-key", "al-no-project");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 403, "project_required",
                            "执行工作流写入无当前项目 -> 403");
    }

    // 业务错误透传：引擎 409 原样到达 HTTP，网关不改写或重试。
    {
        Harness harness;
        harness.m_pFake->setResult("activeLearning:plan-confirm",
                                   errResult(409, "revision_conflict", "版本冲突"));
        auto ctxRequest = makeActiveLearningCtx(
            "POST", "POST /v1/active-learning/plans/{plan_id}/confirm", true);
        setParam(ctxRequest, "plan_id", "plan-7");
        setBody(ctxRequest, R"({"expected_revision":2,"reason":"确认"})");
        setHeader(ctxRequest, "idempotency-key", "al-conflict");
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 409, "revision_conflict",
                            "计划确认 409 revision_conflict 逐字透传");
    }
}

// 路由表：字面量集合/导出先于含参路径；所有写路由声明 kSession + 写权限 + data.manage，
// 读路由声明 kSession + data.read，能力/检查保持 data.read。
void testActiveLearningRouteTable() {
    sp::ApiService service{sp::Config{}};
    sp::Router router = service.buildRouter();
    auto findRoute = [&router](const std::string &strMethod, const std::string &strPath,
                               std::map<std::string, std::string> &mapParams,
                               bool &bMethodMismatch) -> const sp::Route * {
        return router.match(strMethod, strPath, mapParams, bMethodMismatch);
    };

    bool bMethodMismatch = false;
    std::map<std::string, std::string> mapParams;

    const sp::Route *pCapability = findRoute(
        "GET", "/v1/active-learning/capability", mapParams, bMethodMismatch);
    check(pCapability != nullptr &&
              pCapability->m_strName == "GET /v1/active-learning/capability" &&
              pCapability->m_eAuthMode == sp::AuthMode::kSession &&
              !pCapability->m_bRequireWrite &&
              pCapability->m_strRequiredPermission == "data.read",
          "能力路由保持 kSession/data.read/只读");

    const sp::Route *pInspect = findRoute(
        "GET", "/v1/active-learning/feedback/inspect", mapParams, bMethodMismatch);
    check(pInspect != nullptr &&
              pInspect->m_strName == "GET /v1/active-learning/feedback/inspect",
          "反馈检查路由保持不变");

    const sp::Route *pExport = findRoute(
        "GET", "/v1/active-learning/plans/plan-7/export", mapParams, bMethodMismatch);
    check(pExport != nullptr &&
              pExport->m_strName == "GET /v1/active-learning/plans/{plan_id}/export" &&
              mapParams.count("plan_id") == 1 && mapParams.at("plan_id") == "plan-7",
          "导出路由取字面量 export，plan_id 从路径填入");

    const sp::Route *pPlanGet = findRoute(
        "GET", "/v1/active-learning/plans/plan-7", mapParams, bMethodMismatch);
    check(pPlanGet != nullptr &&
              pPlanGet->m_strName == "GET /v1/active-learning/plans/{plan_id}" &&
              mapParams.at("plan_id") == "plan-7",
          "计划详情路由匹配含参路径");

    const sp::Route *pPlanList = findRoute(
        "GET", "/v1/active-learning/plans", mapParams, bMethodMismatch);
    check(pPlanList != nullptr &&
              pPlanList->m_strName == "GET /v1/active-learning/plans",
          "计划列表是独立字面量路由");

    const std::vector<std::pair<std::string, std::string>> vWriteRoutes = {
        {"POST", "/v1/active-learning/feedback"},
        {"POST", "/v1/active-learning/inventories"},
        {"POST", "/v1/active-learning/plans"},
        {"POST", "/v1/active-learning/plans/plan-7/revisions"},
        {"POST", "/v1/active-learning/plans/plan-7/confirm"},
        {"POST", "/v1/active-learning/plans/plan-7/cancel"},
        {"POST", "/v1/active-learning/plans/plan-7/records"}};
    for (const auto &[strMethod, strPath] : vWriteRoutes) {
        const sp::Route *pRoute = findRoute(strMethod, strPath, mapParams, bMethodMismatch);
        check(pRoute != nullptr && pRoute->m_eAuthMode == sp::AuthMode::kSession &&
                  pRoute->m_bRequireWrite &&
                  pRoute->m_strRequiredPermission == "data.manage" &&
                  pRoute->m_eBodyMode == sp::BodyMode::kBuffered,
              "写路由声明 kSession + 写权限 + data.manage: " + strPath);
    }

    const std::vector<std::string> vReadPaths = {
        "/v1/active-learning/feedback", "/v1/active-learning/inventories",
        "/v1/active-learning/plans", "/v1/active-learning/plans/plan-7"};
    for (const std::string &strPath : vReadPaths) {
        const sp::Route *pRoute = findRoute("GET", strPath, mapParams, bMethodMismatch);
        check(pRoute != nullptr && pRoute->m_eAuthMode == sp::AuthMode::kSession &&
                  !pRoute->m_bRequireWrite &&
                  pRoute->m_strRequiredPermission == "data.read" &&
                  pRoute->m_eBodyMode == sp::BodyMode::kNone,
              "读路由声明 kSession + data.read + 无正文: " + strPath);
    }

    // 只注册明确动作：GET 不能调用只写动作（405 由方法不匹配承担）。
    const sp::Route *pWrongMethod = findRoute(
        "GET", "/v1/active-learning/plans/plan-7/confirm", mapParams, bMethodMismatch);
    check(pWrongMethod == nullptr && bMethodMismatch,
          "计划确认不接受 GET（方法不匹配 -> 405）");
}

// 标注工作区换绑不可变预览 v2：管理路由 + 封闭五字段正文，旧绑定版本与索引 blob
// 作为 CAS 条件。网关只做鉴权边界与字段形状校验，目标预览的解析/校验在引擎。
void testAnnotationPreviewRebind() {
    const std::string strRouteName =
        "POST /v1/admin/projects/{id}/annotation-preview-rebind";
    const std::string strBody =
        R"({"package_id":"pkg-source","preview_package_id":"pkg-preview","expected_preview_version":3,"expected_index_blob_id":"idx-old","preview_version":4})";

    // 非管理员：即使持有 data.manage，也不能命中管理员路由的 "admin" 初判权限。
    {
        Harness harness;
        sp::Route route;
        route.m_eAuthMode = sp::AuthMode::kAdminSession;
        route.m_strRequiredPermission = "admin";
        auto ctxRequest = makeCtx("POST", strRouteName);
        ctxRequest.m_pRoute = &route;
        setParam(ctxRequest, "id", "proj-path");
        setBody(ctxRequest, strBody);
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = false;
        ctxRequest.m_infoSession.m_strUserId = "user1";
        ctxRequest.m_infoSession.m_jsPermissions = Json::array({"data.manage"});
        harness.m_upGateway->handle(ctxRequest);
        check(ctxRequest.m_resResponse.m_nStatus == 403 &&
                  !harness.m_pFake->called("annotationRebindPreview"),
              "标注预览重绑：非管理员 403 且不触达引擎");
    }

    // 管理员：项目取路径参数而不是会话当前项目；五个字段原样透传。
    {
        Harness harness;
        harness.m_pFake->setResult("annotationRebindPreview", {200, {{"ok", true}}});
        auto ctxRequest = makeCtx("POST", strRouteName);
        setParam(ctxRequest, "id", "proj-path");
        setBody(ctxRequest, strBody);
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        check(harness.m_pFake->lastCall() == "annotationRebindPreview",
              "标注预览重绑分派到引擎");
        check(harness.m_pFake->m_strRebindProject == "proj-path",
              "重绑项目取路径参数，不取会话当前项目");
        check(harness.m_pFake->m_jsRebindBody.value("package_id", "") == "pkg-source" &&
                  harness.m_pFake->m_jsRebindBody.value("preview_package_id", "") ==
                      "pkg-preview" &&
                  harness.m_pFake->m_jsRebindBody.value("expected_preview_version", 0) == 3 &&
                  harness.m_pFake->m_jsRebindBody.value("expected_index_blob_id", "") ==
                      "idx-old" &&
                  harness.m_pFake->m_jsRebindBody.value("preview_version", 0) == 4,
              "重绑正文五个字段逐项透传");
        check(ctxRequest.m_resResponse.m_nStatus == 200, "重绑成功透传 200");
    }

    // 封闭字段集：未知字段、缺失字段与 0/非整数版本都在网关拒绝，不触达引擎。
    const std::vector<std::pair<std::string, std::string>> vBadBodies = {
        {R"({"package_id":"p","preview_package_id":"q","expected_preview_version":1,"expected_index_blob_id":"i","preview_version":2,"url":"http://evil"})",
         "未知字段"},
        {R"({"package_id":"p","preview_package_id":"q","expected_preview_version":1,"preview_version":2})",
         "缺失 expected_index_blob_id"},
        {R"({"package_id":"p","preview_package_id":"q","expected_preview_version":0,"expected_index_blob_id":"i","preview_version":2})",
         "expected_preview_version 为 0"},
        {R"({"package_id":"p","preview_package_id":"q","expected_preview_version":1,"expected_index_blob_id":"i","preview_version":"2"})",
         "preview_version 非整数"}};
    for (const auto &[strBadBody, strWhat] : vBadBodies) {
        Harness harness;
        auto ctxRequest = makeCtx("POST", strRouteName);
        setParam(ctxRequest, "id", "proj-path");
        setBody(ctxRequest, strBadBody);
        ctxRequest.m_bWebSession = true;
        ctxRequest.m_infoSession.m_bAdmin = true;
        ctxRequest.m_infoSession.m_strUserId = "admin1";
        harness.m_upGateway->handle(ctxRequest);
        checkResponseError(ctxRequest, 400, "invalid_request",
                           "标注预览重绑拒绝" + strWhat);
        check(!harness.m_pFake->called("annotationRebindPreview"),
              "标注预览重绑拒绝" + strWhat + " 未调用引擎");
    }
}

// 路由表：重绑是封闭的 POST 管理路由，只声明 kAdminSession，不需要当前项目。
void testAnnotationPreviewRebindRouteTable() {
    sp::ApiService service{sp::Config{}};
    sp::Router router = service.buildRouter();
    bool bMethodMismatch = false;
    std::map<std::string, std::string> mapParams;
    const sp::Route *pRoute = router.match(
        "POST", "/v1/admin/projects/proj-7/annotation-preview-rebind", mapParams,
        bMethodMismatch);
    check(pRoute != nullptr &&
              pRoute->m_strName ==
                  "POST /v1/admin/projects/{id}/annotation-preview-rebind" &&
              pRoute->m_eAuthMode == sp::AuthMode::kAdminSession && pRoute->m_bRequireAuth &&
              !pRoute->m_bRequireWrite &&
              pRoute->m_eBodyMode == sp::BodyMode::kBuffered &&
              pRoute->m_strRequiredPermission == "admin",
          "预览重绑路由：kAdminSession + admin + buffered 正文");
    check(pRoute != nullptr && mapParams.count("id") == 1 &&
              mapParams.at("id") == "proj-7",
          "预览重绑路由从路径取项目 id");
    mapParams.clear();
    const sp::Route *pWrongMethod = router.match(
        "PUT", "/v1/admin/projects/proj-7/annotation-preview-rebind", mapParams,
        bMethodMismatch);
    check(pWrongMethod == nullptr && bMethodMismatch, "预览重绑只接受 POST（PUT -> 405）");
}

}  // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path pathLogDir =
        fs::temp_directory_path() / ("sp-api-unit-log-" + std::to_string(::getpid()));
    std::error_code resEc;
    fs::create_directories(pathLogDir, resEc);
    sp::logConfigure((pathLogDir / "server.log").string(), (pathLogDir / "audit.log").string(),
                     sp::LogLevel::kError);

    testUploadOptions();
    testStatusCodeMappingTable();
    testFailureCounters();
    testNodeNotMemberNormalization();
    testAuthenticate();
    testRequireAdminSession();
    testBinaryBodyContract();
    testHeadAndChunkedLength();
    testRangeEtagTranslation();
    testPaginationAndCursor();
    testPathParamValidation();
    testWebAuthBackend();
    testStagingBytes();
    testMaintenanceAndGuards();
    testUnknownRoute();
    testConversionAndUploadValidation();
    testConversionClaimCapabilities();
    testAnnotationLeaseRemaining();
    testAdminEndpoints();
    testUploadListingAndFilename();
    testAiTaskCreateFailClosed();
    testAiQcQueueGateway();
    testAiReadProjectPermission();
    testAiManagementCommandOwnAuthorization();
    testRouteDispatch();
    testWorkflowRouteTranslation();
    testActiveLearningRoutes();
    testActiveLearningWorkflowRoutes();
    testActiveLearningRouteTable();
    testAnnotationPreviewRebind();
    testAnnotationPreviewRebindRouteTable();

    std::cout << (g_nFailures == 0 ? "API 协议翻译层单测全部通过" : "API 协议翻译层单测存在失败")
              << ": " << g_nChecks << " 项检查，失败 " << g_nFailures << " 项\n";
    sp::logShutdown();
    return g_nFailures == 0 ? 0 : 1;
}
