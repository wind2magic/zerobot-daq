#pragma once

/**
 * @file permissions.h
 * @brief 项目权限集合的构造、校验与成员判定。
 *
 * 约束：
 *   - `data.read` 是前提权限：非空的显式列表由它开头；显式空列表返回空集合，
 *     即显式撤销全部权限，不补 data.read。
 *   - 未给出显式列表（null）时按旧授权语义：可写授予全部权限，只读仅 `data.read`。
 */

#include <algorithm>
#include <string>
#include "common/jsonutil.h"

namespace sp {
/** @brief 全部已知项目权限，`data.read` 在首位。 */
inline Json allProjectPermissions() {
    return Json::array({"data.read", "data.manage", "data.convert", "annotation.edit",
                        "quality.review", "training.deliver"});
}
/**
 * @brief 由显式权限列表计算有效权限。
 * @param jsExplicit   显式权限数组；null 表示未显式授予。
 * @param bLegacyWrite 未显式授予时的旧授权写权限，仅在 jsExplicit 为 null 时使用。
 * @return 有效权限数组；未知取值被丢弃，不产生错误。
 */
inline Json projectPermissions(const Json &jsExplicit, bool bLegacyWrite) {
    if (jsExplicit.is_null()) {
        return bLegacyWrite ? allProjectPermissions() : Json::array({"data.read"});
    }
    if (jsExplicit.empty()) return Json::array();
    Json jsOut = Json::array({"data.read"});
    for (const auto &jsPermission : allProjectPermissions()) {
        if (jsPermission != "data.read" &&
            std::find(jsExplicit.begin(), jsExplicit.end(), jsPermission) != jsExplicit.end()) {
            jsOut.push_back(jsPermission);
        }
    }
    return jsOut;
}
/** @brief 校验权限数组：必须是字符串数组且每项都在已知权限内。 */
inline bool validProjectPermissions(const Json &jsPermissions) {
    if (!jsPermissions.is_array()) return false;
    const Json jsKnown = allProjectPermissions();
    for (const auto &jsPermission : jsPermissions) {
        if (!jsPermission.is_string() ||
            std::find(jsKnown.begin(), jsKnown.end(), jsPermission) == jsKnown.end()) return false;
    }
    return true;
}
/** @brief 判定权限集合是否包含指定权限；非数组输入一律返回 false。 */
inline bool hasProjectPermission(const Json &jsPermissions, const std::string &strPermission) {
    return jsPermissions.is_array() &&
           std::find(jsPermissions.begin(), jsPermissions.end(), Json(strPermission)) != jsPermissions.end();
}
}  // namespace sp
