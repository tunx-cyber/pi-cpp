#include "pi/ai/model_registry.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

#include "pi/ai/json_util.h"
#include "pi/ai/openai_mini.h"
#include "pi/net/http_client.h"

namespace pi
{

namespace
{

// 镜像 pi models.generated.ts 中 deepseek provider 的两个模型。
// 仅提供元数据（上下文窗口 / maxTokens / thinking 映射）：代码里没有"默认模型"，
// 默认模型由端点 GET /models 决定（见 AgentSession::ensure_model）。
ModelInfo deepseek_v4_flash()
{
    ModelInfo m;
    m.id = "deepseek-v4-flash";
    m.name = "DeepSeek V4 Flash";
    m.api = "openai-completions";
    m.provider = "deepseek";
    m.baseUrl = "https://api.deepseek.com";
    m.reasoning = true;
    m.thinkingLevelMap = {
        {ThinkingLevel::Minimal, std::nullopt}, {ThinkingLevel::Low, std::nullopt},
        {ThinkingLevel::Medium, std::nullopt},  {ThinkingLevel::High, "high"},
        {ThinkingLevel::Xhigh, "max"},
    };
    m.input = {"text"};
    m.contextWindow = 1000000;
    m.maxTokens = 384000;
    return m;
}

ModelInfo deepseek_v4_pro()
{
    ModelInfo m = deepseek_v4_flash();
    m.id = "deepseek-v4-pro";
    m.name = "DeepSeek V4 Pro";
    return m;
}

const std::vector<ModelInfo>& models()
{
    static const std::vector<ModelInfo> models{deepseek_v4_flash(), deepseek_v4_pro()};
    return models;
}

std::string ascii_lower(std::string value)
{
    for (char& c : value)
    {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

size_t common_prefix_length(const std::string& a, const std::string& b)
{
    size_t i = 0;
    while (i < a.size() && i < b.size() && a[i] == b[i]) ++i;
    return i;
}

/** 提取 URL 的 host（去掉 scheme / userinfo / 端口 / 路径）。 */
std::string endpoint_host(const std::string& url)
{
    std::string rest = url;
    if (const auto scheme = rest.find("://"); scheme != std::string::npos)
    {
        rest = rest.substr(scheme + 3);
    }
    if (const auto slash = rest.find_first_of("/?#"); slash != std::string::npos)
    {
        rest.resize(slash);
    }
    if (const auto at = rest.rfind('@'); at != std::string::npos) rest = rest.substr(at + 1);
    if (!rest.empty() && rest.front() == '[')  // IPv6 字面量：[::1]:8080
    {
        const auto close = rest.find(']');
        if (close != std::string::npos) return ascii_lower(rest.substr(0, close + 1));
    }
    if (const auto colon = rest.find(':'); colon != std::string::npos) rest.resize(colon);
    return ascii_lower(rest);
}

}  // namespace

std::optional<ModelInfo> get_model(const std::string& modelId)
{
    for (const auto& model : models())
    {
        if (model.id == modelId) return model;
    }
    return std::nullopt;
}

std::vector<std::string> get_providers()
{
    std::vector<std::string> providers;
    for (const auto& model : models())
    {
        if (std::find(providers.begin(), providers.end(), model.provider) == providers.end())
        {
            providers.push_back(model.provider);
        }
    }
    return providers;
}

std::vector<ModelInfo> get_models(const std::string& provider)
{
    std::vector<ModelInfo> out;
    for (const auto& model : models())
    {
        if (model.provider == provider) out.push_back(model);
    }
    return out;
}

std::optional<ModelInfo> find_model_template(const std::string& modelId, const std::string& baseUrl)
{
    const auto& list = models();
    const std::string id = ascii_lower(modelId);

    // 1) id 前缀与 provider 一致：deepseek-flash / deepseek-v4-pro-2025 → deepseek 家族。
    //    多个候选时取与目标 id 公共前缀最长的一个，尽量贴近具体型号的能力。
    const ModelInfo* best = nullptr;
    size_t best_shared = 0;
    for (const auto& model : list)
    {
        const std::string provider = ascii_lower(model.provider);
        if (provider.empty() || id.compare(0, provider.size(), provider) != 0) continue;
        if (id.size() > provider.size())
        {
            const char separator = id[provider.size()];
            if (separator != '-' && separator != '_' && separator != '/' && separator != ':')
            {
                continue;  // deepseekXYZ 不算同一家族
            }
        }
        const size_t shared = common_prefix_length(id, ascii_lower(model.id));
        if (best == nullptr || shared > best_shared)
        {
            best = &model;
            best_shared = shared;
        }
    }
    if (best != nullptr) return *best;

    // 2) 端点 host 一致：同一服务商的模型共享同一套能力（如 api.deepseek.com）
    const std::string host = endpoint_host(baseUrl);
    if (!host.empty())
    {
        for (const auto& model : list)
        {
            if (endpoint_host(model.baseUrl) == host) return model;
        }
    }
    return std::nullopt;
}

ModelInfo resolve_model_info(const std::string& modelId, const std::string& baseUrl)
{
    if (auto model = get_model(modelId)) return std::move(*model);

    auto model = find_model_template(modelId, baseUrl);
    if (!model)
    {
        model.emplace();
        model->api = "openai-completions";
        model->provider = "custom";
        model->input = {"text", "image"};
        model->contextWindow = 131072;
        model->maxTokens = 32768;
    }
    model->id = modelId;
    model->name = modelId;
    model->baseUrl = baseUrl;
    return std::move(*model);
}

bool models_are_equal(const ModelInfo& a, const ModelInfo& b)
{
    return a.id == b.id && a.provider == b.provider;
}

RemoteModelList parse_model_list_response(long statusCode, const std::string& body)
{
    RemoteModelList result;
    Json payload;
    try
    {
        payload = parse_json_with_repair(body);
    }
    catch (...)
    {
        result.error = statusCode >= 400
                           ? "HTTP " + std::to_string(statusCode) + "（响应不是合法 JSON）"
                           : "响应不是合法 JSON";
        return result;
    }

    if (statusCode >= 400)
    {
        const std::string message = openai::extract_error_message(payload);
        result.error = message.empty() ? "HTTP " + std::to_string(statusCode) : message;
        return result;
    }

    if (!payload.is_object() || !payload.contains("data") || !payload["data"].is_array())
    {
        result.error = "响应缺少 data 数组（不是 OpenAI 兼容的 /models 响应）";
        return result;
    }

    // 只用集合判断重复，输出仍按服务端顺序排列。
    std::unordered_set<std::string> seen;
    for (const auto& item : payload["data"])
    {
        if (!item.is_object()) continue;
        if (!item.contains("id") || !item["id"].is_string()) continue;
        RemoteModel model;
        model.id = item["id"].get<std::string>();
        if (model.id.empty() || !seen.insert(model.id).second) continue;
        if (item.contains("owned_by") && item["owned_by"].is_string())
        {
            model.ownedBy = item["owned_by"].get<std::string>();
        }
        if (item.contains("created") && item["created"].is_number_integer())
        {
            model.created = item["created"].get<int64_t>();
        }
        result.models.push_back(std::move(model));
    }
    return result;
}

RemoteModelList list_remote_models(const std::string& baseUrl, const std::string& apiKey,
                                   std::chrono::milliseconds timeout,
                                   std::shared_ptr<std::atomic<bool>> abort)
{
    RemoteModelList result;
    if (baseUrl.empty())
    {
        result.error = "baseUrl 为空，无法请求 /models";
        return result;
    }

    try
    {
        openai::ClientOptions options;
        options.api_key = apiKey;
        options.base_url = baseUrl;
        options.timeout = timeout;
        options.max_retries = 0;  // 列表是交互命令，失败快速返回而不是重试拖慢 UI
        openai::OpenAIClient client(std::move(options), net::make_http_client(std::move(abort)));

        const auto response = client.perform_request("GET", "/models", "", {});
        return parse_model_list_response(response.status_code, response.body);
    }
    catch (const std::exception& e)
    {
        result.error = e.what();
        return result;
    }
}

}  // namespace pi
