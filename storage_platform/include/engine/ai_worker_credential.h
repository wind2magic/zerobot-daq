#pragma once

/**
 * @file ai_worker_credential.h
 * @brief AI Worker 专用凭据绑定的严格记录与只读解析（未接线、未启用）。
 *
 * 边界：
 *   - 本模块是**独立附加**的持久绑定基础：新的 MetaState 键族
 *     `ai/worker-credential/<64hex session_digest>`，记录只保存会话摘要，绝不保存
 *     专用明文令牌。明文令牌只应在未来 API 入口生成一次并立即用 SHA-256 派生摘要；
 *     本模块从不生成、持久化或回显明文。
 *   - 记录不是 program 会话的包装，也不是通用 Web 会话：schema 与 `session_kind`
 *     固定为专用身份 `ai_worker`，因此不会创建“另一条普通会话”路径。
 *   - 解析只读 MetaState，不读时钟、不访问网络/模型、不提交命令。`now_ms` 由调用方
 *     以可信服务端时间传入。
 *   - 解析三态严格区分：
 *       * `kAbsent`：键不存在（目录未变化）；
 *       * `kDenied`：键存在但记录损坏/摘要不符/已撤销/已过期/账户或登记不满足；
 *       * `kValid`：返回受限期快照。
 *     一旦识别到键，任何解析或复核失败都返回 `kDenied`，**绝不**回退为 `kAbsent` 或
 *     普通认证路径。
 *   - 纯复核使用账户/项目授权/登记的显式快照：非管理员、未禁用、存在该项目
 *     `data.convert`；登记必须存在、启用、ID/用户/项目逐字一致，且
 *     `credential_generation` 等于登记当前 revision 的规范十进制。登记 revision 变化
 *     即使用旧 generation 的凭据失效（不可变 generation 语义）。
 *   - 与 `ai_worker_scope.h` 的专用身份/权限常量保持一致；本模块不修改 Web 会话或
 *     账号记录布局，也不读取 `web-session/` 作为替代身份。
 *
 * 后续最小发行/轮换契约（本 pass 不实现、不注册命令；registry 由 provenance lane 负责）：
 *   - 特性门：仅当 `feature/ai-worker-credential-v1` 启用时允许新发行/轮换。
 *   - `ai_worker_credential_issue_v1`（管理员 `request_authorization`，版本化命令）：
 *       request 必须恰为
 *       `{worker_registration_id,expected_registration_revision,project_id,user_id,
 *         session_digest,issued_at_ms,expires_at_ms,idempotency_key}`。
 *       apply 复核：目标用户存在、未禁用、非管理员；登记存在、启用、ID/用户/项目
 *       与请求一致且当前 revision == expected_registration_revision；用户对项目仍有
 *       `data.convert`；`session_digest` 为 64hex 且键不存在（发行幂等由管理员/op/
 *       digest 决定）。写入单条本模块记录，`credential_generation` 由服务端取
 *       `expected_registration_revision` 的规范十进制，不接受客户端自报。
 *   - `ai_worker_credential_revoke_v1`（管理员，版本化命令）：
 *       request 恰为 `{session_digest,expected_generation,revoked_at_ms,
 *         idempotency_key}`；apply CAS 记录世代/未撤销状态，设置 `revoked=true` 与
 *       正 `revoked_at_ms`；同键重放回放既有事实，不重新激活。
 *   - 轮换：先发行新 digest 的新记录，再撤销旧 digest；或登记 revision 变更后以新
 *       revision 重新发行。任何登记更新都会使旧 generation 凭据复核失败。
 *   - 网关在认证入口计算 `session_digest=SHA-256(raw_token)`，再调用
 *       `resolveAiWorkerCredential`；`kDenied` 映射 4xx 且不得回落普通 handler，
 *       `kAbsent` 才表示没有专用凭据。
 */

#include <cstdint>
#include <string>
#include <string_view>

#include "engine/ai_worker_scope.h"

namespace sp::engine {
class MetaState;
namespace ai {

/** @brief 专用凭据键族；键 = 前缀 + 64hex 会话摘要。 */
inline constexpr char kAiWorkerCredentialPrefix[] = "ai/worker-credential/";
inline constexpr char kAiWorkerCredentialSchema[] = "sp_ai_worker_credential_v1";
/** @brief 记录中的专用身份与唯一作用域；必须与 ai_worker_scope.h 的权限字面量一致。 */
inline constexpr char kAiWorkerCredentialScope[] = "ai.execute";
static_assert(std::string_view(kAiWorkerCredentialScope) ==
              std::string_view(kAiWorkerPermissionAiExecute));
/** @brief 复核要求项目 `data.convert`；不是管理员绕过。 */
inline constexpr char kAiWorkerCredentialProjectPermission[] = "data.convert";
inline constexpr std::size_t kAiWorkerCredentialDigestHex = 64;
inline constexpr std::size_t kAiWorkerCredentialIdHex = 32;
/** @brief 单条记录字节上限；键不是扫描族，读取按单键有界。 */
inline constexpr std::size_t kAiWorkerCredentialMaxRecordBytes = 4096;
/** @brief 用户/项目字段字节上限；不接受 '/' 或控制字符。 */
inline constexpr std::size_t kAiWorkerCredentialFieldMaxBytes = 200;
/** @brief uint64 revision 的规范十进制最多 20 位。 */
inline constexpr std::size_t kAiWorkerCredentialGenerationMaxDigits = 20;
/** @brief 未来发行/轮换命令与特性门的固定字面量（未注册）。 */
inline constexpr char kAiWorkerCredentialIssueOp[] = "ai_worker_credential_issue_v1";
inline constexpr char kAiWorkerCredentialRevokeOp[] = "ai_worker_credential_revoke_v1";
inline constexpr char kAiWorkerCredentialFeatureKey[] = "feature/ai-worker-credential-v1";

/** @brief 稳定结果码；调用方按码处理，不依赖文案。 */
inline constexpr char kAiWorkerCredentialCodeAbsent[] = "ai_worker_credential_absent";
inline constexpr char kAiWorkerCredentialCodeValid[] = "ai_worker_credential_valid";
inline constexpr char kAiWorkerCredentialCodeInvalidDigest[] =
    "ai_worker_credential_invalid_digest";
inline constexpr char kAiWorkerCredentialCodeCorrupt[] = "ai_worker_credential_corrupt";
inline constexpr char kAiWorkerCredentialCodeDigestMismatch[] =
    "ai_worker_credential_digest_mismatch";
inline constexpr char kAiWorkerCredentialCodeRevoked[] = "ai_worker_credential_revoked";
inline constexpr char kAiWorkerCredentialCodeExpired[] = "ai_worker_credential_expired";
inline constexpr char kAiWorkerCredentialCodeContextInvalid[] =
    "ai_worker_credential_context_invalid";
inline constexpr char kAiWorkerCredentialCodeAccountMissing[] =
    "ai_worker_credential_account_missing";
inline constexpr char kAiWorkerCredentialCodeAccountCorrupt[] =
    "ai_worker_credential_account_corrupt";
inline constexpr char kAiWorkerCredentialCodeAccountMismatch[] =
    "ai_worker_credential_account_mismatch";
inline constexpr char kAiWorkerCredentialCodeAccountDisabled[] =
    "ai_worker_credential_account_disabled";
inline constexpr char kAiWorkerCredentialCodeAccountAdmin[] =
    "ai_worker_credential_account_admin";
inline constexpr char kAiWorkerCredentialCodePermissionMissing[] =
    "ai_worker_credential_permission_missing";
inline constexpr char kAiWorkerCredentialCodeRegistrationMissing[] =
    "ai_worker_credential_registration_missing";
inline constexpr char kAiWorkerCredentialCodeRegistrationCorrupt[] =
    "ai_worker_credential_registration_corrupt";
inline constexpr char kAiWorkerCredentialCodeRegistrationDisabled[] =
    "ai_worker_credential_registration_disabled";
inline constexpr char kAiWorkerCredentialCodeRegistrationMismatch[] =
    "ai_worker_credential_registration_mismatch";
inline constexpr char kAiWorkerCredentialCodeGenerationMismatch[] =
    "ai_worker_credential_generation_mismatch";
inline constexpr char kAiWorkerCredentialCodeStorageError[] =
    "ai_worker_credential_storage_error";

/** @brief 解析三态；`kAbsent` 只表示键不存在。 */
enum class AiWorkerCredentialStatus {
    kAbsent = 0,
    kDenied = 1,
    kValid = 2,
};

/**
 * @brief 严格记录；所有字段都由受信发行入口填写，客户端不得自报。
 *
 * `m_strCredentialGeneration` 是登记 revision 的规范十进制（无前导零、> 0）。
 * `m_bHasRevokedAtMs` 区分“未撤销且 revoked_at_ms=null”与“已撤销且有正时间”。
 */
struct AiWorkerCredentialRecord {
    std::string m_strSessionKind = kAiWorkerDedicatedSessionKind;
    std::string m_strSessionDigest;
    std::string m_strUserId;
    std::string m_strProjectId;
    std::string m_strWorkerRegistrationId;
    std::string m_strCredentialGeneration;
    std::string m_strScope = kAiWorkerCredentialScope;
    std::int64_t m_i64IssuedAtMs = 0;
    std::int64_t m_i64ExpiresAtMs = 0;
    bool m_bRevoked = false;
    bool m_bHasRevokedAtMs = false;
    std::int64_t m_i64RevokedAtMs = 0;
};

/** @brief 账户快照；非管理员、未禁用、存在项目 `data.convert`。 */
struct AiWorkerCredentialAccountSnapshot {
    bool m_bFound = false;
    std::string m_strUserId;
    bool m_bDisabled = false;
    bool m_bAdmin = false;
    bool m_bHasProjectGrant = false;
    bool m_bCanConvert = false;
};

/** @brief 登记快照；generation 由 revision 规范十进制派生。 */
struct AiWorkerCredentialRegistrationSnapshot {
    bool m_bFound = false;
    std::string m_strId;
    std::string m_strUserId;
    std::string m_strProjectId;
    bool m_bEnabled = false;
    std::uint64_t m_u64Revision = 0;
};

/** @brief 纯复核结果；不持有明文、不读写存储。 */
struct AiWorkerCredentialCheck {
    bool m_bValid = false;
    std::string m_strCode;
    std::string m_strMessage;
};

/** @brief `kValid` 时返回的受限期快照；不含令牌或摘要以外的秘密。 */
struct AiWorkerCredentialSnapshot {
    std::string m_strSessionKind;
    std::string m_strSessionDigest;
    std::string m_strUserId;
    std::string m_strProjectId;
    std::string m_strWorkerRegistrationId;
    std::string m_strCredentialGeneration;
    std::string m_strScope;
    std::int64_t m_i64ExpiresAtMs = 0;
    std::uint64_t m_u64RegistrationRevision = 0;
};

/** @brief 只读解析结果；`m_strMessage` 是有界诊断，不含明文/原始记录。 */
struct AiWorkerCredentialResolution {
    AiWorkerCredentialStatus m_eStatus = AiWorkerCredentialStatus::kAbsent;
    std::string m_strCode;
    std::string m_strMessage;
    AiWorkerCredentialSnapshot m_snapshot;
};

/** @brief 64 位小写十六进制会话摘要。 */
bool isAiWorkerCredentialDigest(std::string_view vText);

/** @brief 规范无符号十进制：无前导零、非空、最多 20 位、可表示为 uint64。 */
bool isCanonicalAiWorkerCredentialGeneration(const std::string &strValue);

/** @brief 键 = 前缀 + 摘要；摘要非法时返回空串。 */
std::string aiWorkerCredentialKey(const std::string &strSessionDigest);

/**
 * @brief 纯记录校验；`strExpectedSessionDigest` 必须与记录内摘要逐字一致。
 *
 * 失败原因写入 `strMessage`（有界、无明文），调用方不得据文案做安全判断。
 */
bool validateAiWorkerCredentialRecord(const AiWorkerCredentialRecord &record,
                                      const std::string &strExpectedSessionDigest,
                                      std::string &strMessage);

/**
 * @brief 严格解码。
 *
 * 拒绝：超长值、非法 JSON、未知/缺失键、重复键（由 parseJsonStrict 拒绝）、类型不符、
 * schema/身份/作用域不符、非 64hex 或与期望不一致的摘要、非规范 generation、
 * issued/expires/revoked 形状不符。任何失败都不得视为“不存在”。
 */
bool parseAiWorkerCredentialRecord(const std::string &strValue,
                                   const std::string &strExpectedSessionDigest,
                                   AiWorkerCredentialRecord &record,
                                   std::string &strMessage);

/** @brief 规范 JSON 编码；记录不合法时返回空串。 */
std::string encodeAiWorkerCredentialRecord(const AiWorkerCredentialRecord &record);

/**
 * @brief 纯复核：记录 + 账户 + 登记 + 可信时间，无存储/网络/时钟。
 *
 * 校验已撤销、已过期、账户缺失/损坏/禁用/管理员/身份不符、项目 `data.convert` 缺失、
 * 登记缺失/停用/ID/用户/项目不符，以及 generation 是否等于当前 revision 规范十进制。
 */
AiWorkerCredentialCheck recheckAiWorkerCredential(
    const AiWorkerCredentialRecord &record,
    const std::string &strExpectedSessionDigest,
    const AiWorkerCredentialAccountSnapshot &account,
    const AiWorkerCredentialRegistrationSnapshot &registration,
    std::int64_t i64NowMs);

/**
 * @brief 只读解析并复核；只用 MetaState 元数据，不读 Blob/网络/时钟。
 *
 * 键不存在 -> `kAbsent`；摘要非法或键存在但任何读取/解析/复核失败 -> `kDenied`；
 * 全部通过 -> `kValid` 并填充快照。绝不从损坏/撤销记录回退到普通会话。
 */
AiWorkerCredentialResolution resolveAiWorkerCredential(MetaState &meta,
                                                      const std::string &strSessionDigest,
                                                      std::int64_t i64NowMs);

/** @brief 仅 `kValid` 为真。 */
bool aiWorkerCredentialValid(const AiWorkerCredentialResolution &resolution);

/** @brief 三态的稳定文本码。 */
const char *aiWorkerCredentialStatusCode(AiWorkerCredentialStatus eStatus);

}  // namespace ai
}  // namespace sp::engine
