#pragma once

/**
 * @file webrecord.h
 * @brief 账号、会话与用户项目授权的 JSON 编解码。
 *
 * 布局见 `docs/ui-username-password-auth-design.md` §3.1 的 distributed 版；记录以
 * JSON 存于 meta CF，键布局见 `keycodec.h`。
 *
 * 约束：
 *   - 服务引擎与离线引导工具共用同一份编解码；两处各写一份布局，会让引导写入的记录
 *     在服务端读不到。
 *   - 解码对缺失字段取默认值，只有 JSON 不合法才返回 `std::nullopt`。
 *   - `created_index` 只在非 0 时写出：缺字段表示存量会话，两种形状在判定上等价。
 */

#include <optional>
#include <string>

#include "common/jsonutil.h"
#include "engine/types.h"

namespace sp {
namespace engine {

/** @brief 编码账号记录。 */
std::string encodeWebUser(const WebUserRecord &record);
/** @brief 解码账号记录；缺少 `admin` 字段按 false 处理，用于存量记录。 */
std::optional<WebUserRecord> decodeWebUser(const std::string &strJson);

/** @brief 编码会话记录。 */
std::string encodeWebSession(const WebSessionRecord &record);
/** @brief 解码会话记录；缺少 `created_index` 的会话按 0 处理。 */
std::optional<WebSessionRecord> decodeWebSession(const std::string &strJson);

/** @brief 编码用户项目授权记录。 */
std::string encodeUserProject(const WebUserProjectRecord &record);
/** @brief 解码用户项目授权记录；`permissions` 原样保留为 JSON。 */
std::optional<WebUserProjectRecord> decodeUserProject(const std::string &strJson);

}  // namespace engine
}  // namespace sp
