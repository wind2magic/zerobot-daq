/**
 * @file lineage.h
 * @brief 血缘实体身份、关系注册与 native@1 规范投影。
 *
 * 约束：
 *   - 实体与关系的身份只由稳定身份字段计算；展示名、接收时间、位置说明不进入身份。
 *   - native@1 的 links/gaps 必须先经同一规范化函数排序去重，再计算摘要；实时登记、回填、
 *     重试和索引重建共用本文件，避免同一事实在不同路径得到不同摘要。
 *   - 关系方向、允许的端点类型、scope 与角色由编译期注册表固定，上传者不能修改。
 *   - 摘要计算只接受已校验的 JCS 子集：对象键为 ASCII、数值为安全整数、无浮点。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include <vector>

#include "common/jsonutil.h"

namespace sp::engine::lineage {

/** @brief 内部平台适配器输出的投影协议版本。 */
inline constexpr char kNativeProducerVersion[] = "native@1";
/** @brief 单个 native_fact 的 links 上限；超过后按确定性规则分片。 */
inline constexpr size_t kMaxLinksPerFact = 100;
/** @brief 每个分片最多包含的 link 数。 */
inline constexpr size_t kMaxLinksPerPart = 100;
/** @brief 单片 gaps 上限。 */
inline constexpr size_t kMaxGapsPerFact = 10000;
/** @brief business_id 的最大 UTF-8 字节数。 */
inline constexpr size_t kMaxBusinessIdBytes = 256;

/** @brief 一条关系的注册定义（与 relation-registry.json 逐项一致）。 */
struct RelationDef {
    std::string m_strType;
    std::vector<std::string> m_vFromKinds;
    std::vector<std::string> m_vToKinds;
    std::string m_strTrace;
    std::string m_strImpact;
    std::string m_strClassification;
    bool m_bImpactContinues = false;
    std::vector<std::string> m_vAllowedScopes;
    std::vector<std::string> m_vAllowedRoles;
    size_t m_nMinRoles = 0;
};

/** @brief 全量关系注册表，按类型名字节序排列。 */
const std::vector<RelationDef> &relationRegistry();
/** @brief 按类型查找注册项；未知类型返回 nullptr。 */
const RelationDef *findRelation(const std::string &strType);
/** @brief 首版解析器支持的 record_type（内部六类 + 外部十二类）。 */
const std::vector<std::string> &supportedRecordTypes();

/** @brief 校验 JCS 子集：对象键 ASCII、整数安全、拒绝浮点与非有限值。 */
bool validateLineageSubset(const Json &jsValue, std::string &strError);

/** @brief 实体身份投影：剔除不参与身份的展示与可选断言摘要。 */
Json entityIdentity(const Json &jsEntityRef);
/** @brief 校验 entity_ref 的 kind、必填字段、字段集合与取值。 */
bool validateEntityRef(const Json &jsEntityRef, std::string &strError);
/** @brief node_id = SHA256(JCS({project_id, identity})) 的前 32 个十六进制字符。 */
std::string nodeId(const std::string &strProjectId, const Json &jsEntityRef);

/** @brief 校验 relation_assertion 的字段、端点类型、scope 与角色约束。 */
/**
 * @brief 校验更正链语义（§12.4）。
 *
 * @param jsCorrection 记录的 correction 块。
 * @param jsRecordType 更正方 record_type。
 * @param strComponent 更正方 producer.component。
 * @param jsSubject 更正方主体（entity_ref）。
 * @param jsParentSubject 被更正记录的主体；nullopt 表示父记录尚未到达。
 * @param vAncestors 已见过的父 record_id 链，用于环检测。
 * @note 父未到达不算错误：调用方按 pending_reference 处理并登记等待索引。
 */
bool validateCorrectionChain(const Json &jsCorrection, const std::string &strRecordType,
                             const std::string &strComponent, const Json &jsSubject,
                             const std::optional<Json> &optParentSubject,
                             const std::vector<std::string> &vAncestors, std::string &strError);

bool validateRelationAssertion(const Json &jsLink, std::string &strError);

/**
 * @brief 计算事实的 record_sha256。
 *
 * 对象形状：{record_type, record_id, producer, occurred_at, event_seq, correction, payload}；
 * 内部 native 事实的 producer 固定为 platform/<record_type>、版本 native@1，时间/序号/
 * 更正为 null，payload 为完整 native_fact。
 */
std::string recordSha256(const Json &jsNativeFact);

/** @brief evidence_id = SHA256(JCS({project_id, producer, record_id, record_sha256})) 前 32 hex。 */
std::string evidenceId(const std::string &strProjectId, const std::string &strProducerComponent,
                       const std::string &strRecordId, const std::string &strRecordSha256);

/**
 * @brief relation_id = SHA256(JCS({from, to, type, scope, record_sha256})) 前 32 hex。
 *
 * 端点为剔除可选断言摘要后的实体身份；同一事实重传得到同一 relation_id。
 */
std::string relationId(const std::string &strProjectId, const Json &jsFrom, const Json &jsTo,
                       const std::string &strType, const std::string &strScope,
                       const std::string &strRecordSha256);

/**
 * @brief 就地规范化 native_fact 的 links 与 gaps。
 *
 * - input_roles 按 UTF-8 字节升序排序并去重。
 * - links 按 (type, JCS(from), JCS(to), scope, JCS(input_roles)) 升序去重。
 * - gaps 按 (field, reason) 的 UTF-8 字节升序去重。
 *
 * 规范化只作用于本函数；调用方持有的外部 payload 与业务数组保持原顺序。
 */
bool normalizeNativeFact(Json &jsFact, std::string &strError);

/** @brief 校验 native_fact 的字段、注册表约束与“已规范化”状态。 */
bool validateNativeFact(const Json &jsFact, std::string &strError);

/**
 * @brief 按 100 条 link 把已规范化的 native_fact 拆成确定性分片。
 *
 * 单片不加 part 后缀；多片时 native_id 追加 /part/000001 等至少六位序号。每片复制相同的
 * gaps 与源引用。返回空表示失败（strError 给出原因）。
 */
std::vector<Json> shardNativeFact(const Json &jsCanonicalFact, std::string &strError);

}  // namespace sp::engine::lineage
