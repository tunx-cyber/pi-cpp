#pragma once

#include <string>

namespace pi
{

/** 已解析的搜索服务配置。工具只使用这里提供的端点和密钥。 */
struct WebSearchConfig
{
    std::string apiKey;
    std::string baseUrl = "https://api.deepseek.com/anthropic/v1";
    std::string model = "deepseek-flash";  // 联网工具要求 deepseek-flash（见 web_tools 指南）
    int maxTokens = 512;                   // 只取搜索结果块，回答正文会丢弃
    int maxResults = 8;
};

}  // namespace pi
