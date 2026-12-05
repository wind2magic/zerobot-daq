/**
 * @file ai_openai_catalog_unit.cpp
 * @brief AI 模型目录的纯编解码/路由登记单测。
 *
 * 不启动引擎、不访问网络：libcurl 查询路径只覆盖"参数不合法时在发请求前失败"
 * 两个分支；成功路径由父任务在真实集成环境验证。
 */

#include <cstddef>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "api/service.h"
#include "common/ai_openai_catalog.h"
#include "common/config.h"
#include "http/router.h"

namespace {

using namespace sp;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

void testBuildUrl() {
    std::string strUrl;
    check(ai_catalog::buildModelsUrl("https://api.openai.com/v1", strUrl) &&
              strUrl == "https://api.openai.com/v1/models",
          "官方根拼出 /models");
    check(ai_catalog::buildModelsUrl("https://api.r4.codes/v1", strUrl) &&
              strUrl == "https://api.r4.codes/v1/models",
          "具名根拼出 /models");

    check(!ai_catalog::buildModelsUrl("http://api.openai.com/v1", strUrl),
          "拒绝明文 http");
    check(!ai_catalog::buildModelsUrl("https://api.openai.com/v1?x=1", strUrl),
          "拒绝查询串");
    check(!ai_catalog::buildModelsUrl("https://api.openai.com/v1#x", strUrl),
          "拒绝片段");
    check(!ai_catalog::buildModelsUrl("https://user@api.openai.com/v1", strUrl),
          "拒绝用户信息");
    check(!ai_catalog::buildModelsUrl("https://api.openai.com", strUrl),
          "拒绝没有 /v1 的根");
    check(!ai_catalog::buildModelsUrl("https://api.openai.com/v1\n", strUrl),
          "拒绝控制字符");
}

void testModelId() {
    check(ai_catalog::isValidModelId("gpt-4o-2024-08-06"), "常见模型 ID 合法");
    check(ai_catalog::isValidModelId("ft:gpt-4o:acme:7"), "微调 ID 合法");
    check(ai_catalog::isValidModelId("anthropic/claude-3-5-sonnet"), "带斜杠 ID 合法");
    check(!ai_catalog::isValidModelId(""), "空 ID 非法");
    check(!ai_catalog::isValidModelId(std::string(std::size_t{201}, 'a')), "超长 ID 非法");
    check(!ai_catalog::isValidModelId("bad id"), "含空格 ID 非法");
    check(!ai_catalog::isValidModelId("bad\nid"), "含控制字符 ID 非法");
    check(!ai_catalog::isValidModelId("bad\"id"), "含引号 ID 非法");
}

void testParseModels() {
    std::vector<ai_catalog::Model> vModels;
    const std::string strBody = R"({"object":"list","data":[
        {"id":"gpt-4o","object":"model"},
        {"id":"gpt-4o-mini","object":"model"},
        {"id":"gpt-4o","object":"model"},
        {"id":"bad id","object":"model"},
        {"id":7,"object":"model"},
        {"object":"model"},
        {"id":"echo-sk-abc"},
        {"id":"o3-deep-research"}
    ]})";
    check(ai_catalog::parseModelsBody(strBody, "sk-abc", vModels) && vModels.size() == 3,
          "只保留合法、去重且不含密钥回显的 ID");
    check(vModels.size() == 3 && vModels[0].m_strId == "gpt-4o" &&
              vModels[1].m_strId == "gpt-4o-mini" &&
              vModels[2].m_strId == "o3-deep-research",
          "保留上游顺序");

    check(!ai_catalog::parseModelsBody("[]", "k", vModels), "顶层非对象拒绝");
    check(!ai_catalog::parseModelsBody(R"({"data":{}})", "k", vModels),
          "data 非数组拒绝");
    check(!ai_catalog::parseModelsBody(R"({"models":[]})", "k", vModels),
          "缺少 data 拒绝");
    check(!ai_catalog::parseModelsBody("{not-json", "k", vModels), "坏 JSON 拒绝");

    const std::string strHuge =
        R"({"data":[{"id":")" + std::string(ai_catalog::kMaxModelsResponseBytes, 'a') + "\"}]}";
    check(!ai_catalog::parseModelsBody(strHuge, "k", vModels), "超过响应字节上限拒绝");

    std::string strMany = R"({"data":[)";
    for (std::size_t nIndex = 0; nIndex < ai_catalog::kMaxCatalogModels + 5; ++nIndex) {
        if (nIndex != 0) strMany += ",";
        strMany += R"({"id":"m-)" + std::to_string(nIndex) + R"("})";
    }
    strMany += "]}";
    check(ai_catalog::parseModelsBody(strMany, "never-echoed", vModels) &&
              vModels.size() == ai_catalog::kMaxCatalogModels,
          "结果数按上限截断");
}

void testFetchRejectsBeforeEgress() {
    // 非 https / 空 Key 都在 libcurl 初始化前返回，不会产生任何外部请求。
    const ai_catalog::Result resHttp =
        ai_catalog::fetchModels("http://api.openai.com/v1", "sk-test");
    check(resHttp.m_eStatus == ai_catalog::Status::kInvalidInput,
          "明文根在发请求前拒绝");
    const ai_catalog::Result resNoKey =
        ai_catalog::fetchModels("https://api.openai.com/v1", "");
    check(resNoKey.m_eStatus == ai_catalog::Status::kInvalidInput,
          "空 Key 在发请求前拒绝");
    const ai_catalog::Result resBadKey =
        ai_catalog::fetchModels("https://api.openai.com/v1", "sk test");
    check(resBadKey.m_eStatus == ai_catalog::Status::kInvalidInput,
          "含空格的 Key 在发请求前拒绝");
}

void testRouteRegistration() {
    ApiService service{Config{}};
    Router router = service.buildRouter();
    std::map<std::string, std::string> mapParams;
    bool bMethodMismatch = false;
    const Route *pRoute = router.match("POST", "/v1/admin/ai/openai-models", mapParams,
                                       bMethodMismatch);
    check(pRoute != nullptr, "模型目录路由已登记");
    if (pRoute == nullptr) return;
    check(pRoute->m_eAuthMode == AuthMode::kAdminSession, "模型目录要求管理员会话");
    check(pRoute->m_eBodyMode == BodyMode::kStreamed, "模型目录使用流式正文");
    check(pRoute->m_u64MaxBody == 4096U, "模型目录正文上限 4 KiB");
    check(!pRoute->m_bRequireWrite, "模型目录不是项目写操作");
    check(pRoute->m_strRequiredPermission == "admin", "模型目录声明 admin 权限");
    check(!bMethodMismatch, "模型目录仅 POST");
}

}  // namespace

int main() {
    testBuildUrl();
    testModelId();
    testParseModels();
    testFetchRejectsBeforeEgress();
    testRouteRegistration();

    std::cout << "AI 模型目录单测：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
