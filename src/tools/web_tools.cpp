#include "pi/tools/web_tools.h"

#include <chrono>

#include <algorithm>
#include <map>
#include <set>
#include <utility>

#include "pi/ai/openai_mini.h"
#include "pi/net/http_client.h"
#include "pi/tools/text_tool.h"

namespace pi
{
namespace
{

/** 取字符串字段：缺失、null 或类型不符时返回空串（服务端的 snippet/title/page_age 可能为 null）。
 */
std::string json_str(const Json& obj, const char* key)
{
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return "";
    return it->get<std::string>();
}

// ---------- web fetch ----------

struct FetchResult
{
    long statusCode = 0;
    std::string body;
    std::string contentType;
    std::string error;
};

/** 按 UTF-8 字符边界截断到最多 max_chars 个字符，不会切断多字节字符。 */
std::string truncate_utf8_chars(const std::string& text, size_t max_chars)
{
    if (text.size() <= max_chars) return text;
    size_t i = 0;
    size_t count = 0;
    while (i < text.size() && count < max_chars)
    {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0)
        {
            len = 2;
        }
        else if ((c & 0xF0) == 0xE0)
        {
            len = 3;
        }
        else if ((c & 0xF8) == 0xF0)
        {
            len = 4;
        }
        if (i + len > text.size()) break;
        i += len;
        ++count;
    }
    return text.substr(0, i);
}

FetchResult fetch_url(const std::string& url, int timeout_seconds, size_t max_bytes,
                      const std::shared_ptr<std::atomic<bool>>& signal)
{
    FetchResult result;
    net::HttpRequest req;
    req.method = "GET";
    req.url = url;
    req.headers["User-Agent"] = "pi-cpp-fetch/1.0";
    req.timeout = std::chrono::seconds(timeout_seconds);
    req.max_body_bytes = max_bytes;
    req.max_redirects = 5;
    req.allow_cross_origin_redirects = true;
    req.accept_compression = true;
    try
    {
        auto response = net::make_http_client(signal)->request(req);
        result.statusCode = response.status_code;
        result.body = std::move(response.body);
        if (auto it = response.headers.find("content-type"); it != response.headers.end())
            result.contentType = it->second;
    }
    catch (const std::exception& e)
    {
        result.error = signal && signal->load() ? "aborted" : e.what();
    }
    return result;
}

// ---------- web search ----------

// DeepSeek Anthropic 兼容 Messages API 版本（联网工具只在 Messages API 下用该头）
constexpr const char* kWebSearchApiVersion = "2023-06-01";

/** 从 URL 提取 host（"://" 之后到第一个 / ? # 之间），作为无标题来源的兜底标签。 */
std::string hostname_of(const std::string& url)
{
    const size_t scheme = url.find("://");
    const size_t start = scheme == std::string::npos ? 0 : scheme + 3;
    const size_t slash = url.find_first_of("/?#", start);
    return url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
}

/**
 * DeepSeek 原生 web search：经 Anthropic 兼容 Messages API 声明 deepseek_web_search
 * 服务端工具（见 web_tools 指南），由服务端完成检索，客户端只解析 web_search_tool_result 块。
 * 请求失败时通过 WebSearchResult::error 返回原因。
 */
WebSearchResult deepseek_web_search(const std::string& query,
                                    const std::shared_ptr<std::atomic<bool>>& signal,
                                    const WebSearchConfig& config)
{
    WebSearchResult result;
    if (config.apiKey.empty())
    {
        result.error =
            "Missing search API key. Set DEEPSEEK_SEARCH_API_KEY before using web_search.";
        return result;
    }

    try
    {
        net::HttpRequest req;
        req.method = "POST";
        req.url = config.baseUrl + "/messages";
        req.body = build_web_search_request(query, config).dump();
        // 兼容 DeepSeek 官方端点及使用 Bearer 鉴权的代理。
        req.headers = {{"x-api-key", config.apiKey},
                       {"authorization", "Bearer " + config.apiKey},
                       {"anthropic-version", kWebSearchApiVersion},
                       {"content-type", "application/json"},
                       {"accept", "application/json"}};
        req.timeout = std::chrono::seconds(30);
        req.max_body_bytes = 5 * 1024 * 1024;

        const auto response = net::make_http_client(signal)->request(req);
        const auto payload = Json::parse(response.body, nullptr, false);
        if (response.status_code / 100 != 2)
        {
            result.error = openai::extract_error_message(payload);
            if (result.error.empty())
                result.error =
                    "DeepSeek search API error (HTTP " + std::to_string(response.status_code) + ")";
        }
        else if (payload.is_discarded())
        {
            result.error = "DeepSeek returned an unprocessable response body";
        }
        else
        {
            return map_deepseek_search_response(payload, config.maxResults);
        }
    }
    catch (const std::exception& e)
    {
        result.error = signal && signal->load() ? "aborted"
                                                : std::string("search request failed: ") + e.what();
    }
    return result;
}

}  // namespace

Json build_web_search_request(const std::string& query, const WebSearchConfig& config)
{
    Json body;
    body["model"] = config.model;
    body["max_tokens"] = config.maxTokens;
    // 关闭思考：开启后 deepseek_web_search 变成深度思考搜索（多步 open_page/find_in_page），
    // 一次工具调用要跑十几步，过重
    body["thinking"] = Json{{"type", "disabled"}};
    body["messages"] = Json::array(
        {Json{{"role", "user"},
              {"content",
               Json::array({Json{{"type", "text"},
                                 {"text", "Perform a web search for the query: " + query}}})}}});
    body["tools"] =
        Json::array({Json{{"type", "deepseek_web_search"}, {"name", "deepseek_web_search"}}});
    return body;
}

WebSearchResult map_deepseek_search_response(const Json& response, int maxResults)
{
    WebSearchResult result;
    if (!response.is_object() || !response.contains("content") || !response["content"].is_array())
    {
        result.error = "DeepSeek returned an unprocessable search response";
        return result;
    }

    std::string answer;  // 模型回答正文（没有搜索结果时兜底）
    std::map<std::string, std::string> cited_snippets;  // url → cited_text（snippet 兜底）
    std::vector<WebSearchSource> sources;
    std::set<std::string> seen;
    std::string search_error;  // web_search_tool_result_error 的 error_code

    for (const auto& block : response["content"])
    {
        if (!block.is_object()) continue;
        const std::string type = json_str(block, "type");
        if (type == "text")
        {
            if (block.contains("text") && block["text"].is_string())
            {
                answer += block["text"].get<std::string>();
            }
            if (!block.contains("citations") || !block["citations"].is_array()) continue;
            for (const auto& cite : block["citations"])
            {
                if (!cite.is_object()) continue;
                const std::string url = json_str(cite, "url");
                const std::string cited = json_str(cite, "cited_text");
                if (!url.empty() && !cited.empty()) cited_snippets.emplace(url, cited);
            }
            continue;
        }
        if (type != "web_search_tool_result") continue;
        if (!block.contains("content") || !block["content"].is_array()) continue;
        for (const auto& item : block["content"])
        {
            if (!item.is_object()) continue;
            const std::string item_type = json_str(item, "type");
            if (item_type == "web_search_tool_result_error")
            {
                if (search_error.empty()) search_error = json_str(item, "error_code");
                continue;
            }
            if (item_type != "web_search_result") continue;
            const std::string url = json_str(item, "url");
            if (url.empty() || !seen.insert(url).second) continue;  // 重复 URL 按首次出现去重
            WebSearchSource src;
            src.url = url;
            src.title = json_str(item, "title");
            src.snippet = json_str(item, "snippet");
            src.publishedAt = json_str(item, "page_age");
            sources.push_back(std::move(src));
        }
    }

    if (sources.empty())
    {
        if (answer.find_first_not_of(" \t\r\n") != std::string::npos)
        {
            result.content = std::move(answer);
            return result;
        }
        result.error = search_error.empty() ? "DeepSeek did not run a web search for this query"
                                            : "web search failed: " + search_error;
        return result;
    }

    // 结果项自带 snippet 时优先用它；没有则用回答里的 citations 兜底
    for (auto& source : sources)
    {
        if (!source.snippet.empty()) continue;
        const auto it = cited_snippets.find(source.url);
        if (it != cited_snippets.end()) source.snippet = it->second;
    }

    if (maxResults > 0 && static_cast<int>(sources.size()) > maxResults)
    {
        sources.resize(static_cast<size_t>(maxResults));
        result.truncated = true;
    }
    result.sources = std::move(sources);
    return result;
}

/** 将搜索结果格式化为面向模型的 markdown 文本（镜像 formatSearchOutput）。 */
std::string format_search_output(const WebSearchResult& result)
{
    std::vector<std::string> parts;
    if (!result.content.empty()) parts.push_back(result.content);

    if (!result.sources.empty())
    {
        std::string lines;
        for (const auto& source : result.sources)
        {
            const std::string label = source.title.empty() ? hostname_of(source.url) : source.title;
            std::vector<std::string> meta;
            if (!source.snippet.empty()) meta.push_back(source.snippet);
            if (!source.publishedAt.empty()) meta.push_back("(" + source.publishedAt + ")");
            std::string suffix;
            for (size_t i = 0; i < meta.size(); ++i)
            {
                suffix += (i == 0 ? " — " : " ") + meta[i];
            }
            lines += "- [" + label + "](" + source.url + ")" + suffix + "\n";
        }
        parts.push_back("Sources:\n" + lines);
    }
    else if (result.content.empty())
    {
        parts.push_back("No results found.");
    }

    if (result.truncated)
    {
        parts.push_back("(Showing the first " + std::to_string(result.sources.size()) +
                        " sources. Refine the query for more.)");
    }
    parts.push_back("Cite the relevant URLs above as markdown links in your answer.");

    std::string out;
    for (size_t i = 0; i < parts.size(); ++i)
    {
        if (i > 0) out += "\n\n";
        out += parts[i];
    }
    return out;
}

AgentTool make_web_fetch_tool()
{
    return make_text_tool(
        "web_fetch", "Fetch a web page by URL and return its content as text.",
        Json{{"type", "object"},
             {"properties",
              Json{{"url", Json{{"type", "string"}, {"description", "Full http(s) URL to fetch"}}},
                   {"max_chars", Json{{"type", "integer"},
                                      {"description",
                                       "Maximum characters to return (UTF-8 safe, default 20000, "
                                       "max 100000)"}}},
                   {"timeout_seconds",
                    Json{{"type", "integer"},
                         {"description", "Timeout in seconds (default 15, max 60)"}}}}},
             {"required", Json::array({"url"})}},
        [](const Json& args, const std::shared_ptr<std::atomic<bool>>& signal) -> std::string
        {
            // LLM 可能传错参数类型（nlohmann 的 get<type>() 会抛异常），整体兜底避免整轮失败
            try
            {
                const std::string url = args.value("url", "");
                const int max_chars =
                    args.contains("max_chars") ? args["max_chars"].get<int>() : 20000;
                const int timeout_seconds =
                    args.contains("timeout_seconds") ? args["timeout_seconds"].get<int>() : 15;
                // 上限兜底：防模型传超大值导致大额下载
                const int char_cap = std::clamp(max_chars, 1, 100000);
                // 下载上限按 UTF-8 最多 4 字节/字符放大，截断时再按字符边界精确裁剪
                const size_t max_bytes = static_cast<size_t>(char_cap) * 4;
                const auto fetched =
                    fetch_url(url, std::clamp(timeout_seconds, 1, 60), max_bytes, signal);

                std::string text;
                if (!fetched.error.empty())
                {
                    text = "[web_fetch error] " + fetched.error;
                }
                else
                {
                    text = "status: " + std::to_string(fetched.statusCode);
                    if (!fetched.contentType.empty())
                    {
                        text += "\ncontent-type: " + fetched.contentType;
                    }
                    const std::string body_text =
                        truncate_utf8_chars(fetched.body, static_cast<size_t>(char_cap));
                    text += "\n\n" + body_text;
                    if (body_text.size() < fetched.body.size())
                    {
                        text += "\n[... truncated]";
                    }
                }
                return text.empty() ? "(empty response)" : text;
            }
            catch (const std::exception& e)
            {
                return std::string("[web_fetch error] invalid arguments: ") + e.what();
            }
        });
}

AgentTool make_web_search_tool(const WebSearchConfig& searchConfig)
{
    return make_text_tool(
        "web_search",
        "Search the web for current information. Returns an optional summary answer and a list "
        "of source URLs.",
        Json{{"type", "object"},
             {"properties",
              Json{{"query", Json{{"type", "string"}, {"description", "The search query."}}}}},
             {"required", Json::array({"query"})}},
        [searchConfig](const Json& args,
                       const std::shared_ptr<std::atomic<bool>>& signal) -> std::string
        {
            const std::string query = args.value("query", "");
            if (query.empty() || query.find_first_not_of(" \t\r\n") == std::string::npos)
            {
                return "[web_search error] query must be a non-empty string";
            }
            const auto search = deepseek_web_search(query, signal, searchConfig);
            if (!search.error.empty()) return "[web_search error] " + search.error;
            return format_search_output(search);
        });
}

}  // namespace pi
