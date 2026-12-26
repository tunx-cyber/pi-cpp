#include "pi/tools/coding_tools.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#include "test_utils/fake_http_server.h"
#include "test_utils/scoped_env_var.h"

namespace pi
{
namespace
{

ToolResult run_tool(const AgentTool& tool, const Json& args,
                    const std::shared_ptr<std::atomic<bool>>& signal)
{
    return tool.execute("test-call", args, signal);
}

ToolResult run_tool(const AgentTool& tool, const Json& args)
{
    return run_tool(tool, args, std::make_shared<std::atomic<bool>>(false));
}

const AgentTool& web_fetch_tool()
{
    static const std::vector<AgentTool> tools = make_coding_tools(".");
    static const auto it = std::find_if(
        tools.begin(), tools.end(), [](const AgentTool& tool) { return tool.name == "web_fetch"; });
    return *it;
}

class WorkspaceToolsTest : public ::testing::Test
{
   protected:
    void SetUp() override
    {
        std::string pattern = (std::filesystem::temp_directory_path() / "pi_tools_XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        temp = pattern;
        root = temp / "project";
        std::filesystem::create_directories(root / "build");
        std::ofstream(root / "CMakeLists.txt") << "project(test)\n";
        tools = make_coding_tools((root / "build").string());
    }

    void TearDown() override
    {
        if (!temp.empty()) std::filesystem::remove_all(temp);
    }

    std::string run(const std::string& name, const Json& args)
    {
        const auto it = std::find_if(tools.begin(), tools.end(),
                                     [&](const AgentTool& tool) { return tool.name == name; });
        if (it == tools.end())
        {
            ADD_FAILURE() << "Missing tool " << name;
            return {};
        }
        const auto result = run_tool(*it, args);
        EXPECT_EQ(result.content.size(), 1u);
        if (result.content.empty()) return {};
        EXPECT_EQ(result.content.front().type, BlockType::Text);
        return result.content.front().text;
    }

    std::filesystem::path temp;
    std::filesystem::path root;
    std::vector<AgentTool> tools;
};

TEST_F(WorkspaceToolsTest, RegistersDefaultToolsInOrder)
{
    std::vector<std::string> names;
    for (const auto& tool : tools) names.push_back(tool.name);
    EXPECT_EQ(names, (std::vector<std::string>{"read", "bash", "edit", "write", "grep", "find",
                                               "ls", "web_fetch", "web_search"}));
}

TEST_F(WorkspaceToolsTest, BuildDirectoryUsesProjectRootWorkspace)
{
    EXPECT_EQ(run("read", {{"path", "CMakeLists.txt"}}), "project(test)\n");
    EXPECT_EQ(run("read", {{"path", "../CMakeLists.txt"}}), "project(test)\n");
    EXPECT_EQ(run("bash", {{"command", "pwd"}}), root.string() + "\n");
    EXPECT_EQ(run("bash", {{"command", "pwd"}, {"cwd", "build"}}),
              (root / "build").string() + "\n");
}

TEST_F(WorkspaceToolsTest, FileToolsUseTheSameProjectRoot)
{
    const std::string path = "src/hello.txt";
    const std::string absolute = (root / path).string();
    EXPECT_EQ(run("write", {{"path", path}, {"content", "one\ntwo\n"}}),
              "Wrote 8 bytes to " + absolute);
    EXPECT_EQ(
        run("edit", {{"path", path}, {"oldString", "two"}, {"newString", "three"}}).find("Edited "),
        0u);
    EXPECT_EQ(run("read", {{"path", absolute}}), "one\nthree\n");
    EXPECT_EQ(run("grep", {{"pattern", "three"}}), absolute + ":2: three\n");
    EXPECT_EQ(run("find", {{"path", "src"}}), absolute + "\n");
    EXPECT_EQ(run("ls", {{"path", "src"}}), "hello.txt\n");
}

TEST_F(WorkspaceToolsTest, RejectsPathsAndWorkingDirectoriesOutsideProject)
{
    std::filesystem::create_directory_symlink(temp, root / "link");
    for (const std::string dir : {"../..", "link"})
    {
        EXPECT_EQ(run("write", {{"path", dir + "/outside"}, {"content", "no"}}),
                  "Error: path must stay inside the workspace");
        EXPECT_FALSE(std::filesystem::exists(temp / "outside"));
        EXPECT_EQ(run("bash", {{"command", "pwd"}, {"cwd", dir}}),
                  "[bash error] working directory must stay inside the workspace");
    }
}

TEST(CodingToolsTest, WebFetchRejectsNonHttpUrls)
{
    // 非 http(s) 协议应在发请求前被拒绝，无需访问网络
    const auto result = run_tool(web_fetch_tool(), Json{{"url", "ftp://example.com/file"}});
    ASSERT_FALSE(result.content.empty());
    EXPECT_NE(
        result.content.front().text.find("[web_fetch error] only http/https URLs are supported"),
        std::string::npos);
}

TEST(CodingToolsTest, WebFetchReturnsBodyAndContentType)
{
    pi_test::FakeHttpServer server(
        [](const std::string& path) -> std::string
        {
            if (path == "/hello")
            {
                return "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 13\r\n\r\n"
                       "Hello, world!";
            }
            return "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
        });
    const auto result = run_tool(web_fetch_tool(), Json{{"url", server.url("/hello")}});
    ASSERT_FALSE(result.content.empty());
    const auto& text = result.content.front().text;
    EXPECT_NE(text.find("status: 200"), std::string::npos);
    EXPECT_NE(text.find("content-type: text/plain"), std::string::npos);
    EXPECT_NE(text.find("Hello, world!"), std::string::npos);
    EXPECT_EQ(text.find("[web_fetch error]"), std::string::npos);
}

TEST(CodingToolsTest, WebFetchPassesThroughHttpErrorStatus)
{
    pi_test::FakeHttpServer server(
        [](const std::string&) -> std::string
        { return "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\nnope"; });
    const auto result = run_tool(web_fetch_tool(), Json{{"url", server.url("/missing")}});
    ASSERT_FALSE(result.content.empty());
    const auto& text = result.content.front().text;
    EXPECT_NE(text.find("status: 404"), std::string::npos);
    EXPECT_NE(text.find("nope"), std::string::npos);
    EXPECT_EQ(text.find("[web_fetch error]"), std::string::npos);
}

TEST(CodingToolsTest, WebFetchTruncatesToUtf8CharBoundary)
{
    pi_test::FakeHttpServer server(
        [](const std::string&) -> std::string
        {
            // "你好π"= 3 字符 × 3 字节 = 9 字节；22 组 = 198 字节（66 字符），
            // 落在 max_bytes（4×50=200）硬上限之内，触发字符级截断路径；
            // 超过上限会走 "response too large" 错误而非截断
            std::string body;
            for (int i = 0; i < 22; ++i) body += "你好π";
            return "HTTP/1.1 200 OK\r\nContent-Type: text/plain; "
                   "charset=utf-8\r\nContent-Length: " +
                   std::to_string(body.size()) + "\r\n\r\n" + body;
        });
    const auto result =
        run_tool(web_fetch_tool(), Json{{"url", server.url("/utf8")}, {"max_chars", 50}});
    // 50 字符 = 16 组"你好π"（48 字符）+ "你好"，截断点必须落在字符边界、不切断多字节字符
    std::string expected_body;
    for (int i = 0; i < 16; ++i) expected_body += "你好π";
    expected_body += "你好";
    const std::string expected = "status: 200\ncontent-type: text/plain; charset=utf-8\n\n" +
                                 expected_body + "\n[... truncated]";
    ASSERT_FALSE(result.content.empty());
    EXPECT_EQ(result.content.front().text, expected);
}

TEST(CodingToolsTest, WebFetchFollowsRedirects)
{
    pi_test::FakeHttpServer server(
        [](const std::string& path) -> std::string
        {
            if (path == "/redirect")
            {
                return "HTTP/1.1 302 Found\r\nLocation: /hello\r\nContent-Length: 0\r\n\r\n";
            }
            if (path == "/hello")
            {
                return "HTTP/1.1 200 OK\r\nContent-Length: 13\r\n\r\nHello, world!";
            }
            return "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
        });
    const auto result = run_tool(web_fetch_tool(), Json{{"url", server.url("/redirect")}});
    ASSERT_FALSE(result.content.empty());
    const auto& text = result.content.front().text;
    EXPECT_NE(text.find("status: 200"), std::string::npos);
    EXPECT_NE(text.find("Hello, world!"), std::string::npos);
}

TEST(CodingToolsTest, WebFetchAbortsWhenSignalSet)
{
    pi_test::FakeHttpServer server([](const std::string&) -> std::string
                                   { return "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"; });
    const auto signal = std::make_shared<std::atomic<bool>>(true);
    const auto result = run_tool(web_fetch_tool(), Json{{"url", server.url("/big")}}, signal);
    ASSERT_FALSE(result.content.empty());
    EXPECT_NE(result.content.front().text.find("[web_fetch error] aborted"), std::string::npos);
}

TEST(CodingToolsTest, WebFetchTimesOut)
{
    pi_test::FakeHttpServer server(
        [](const std::string&) -> std::string
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            return "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
        });
    const auto result =
        run_tool(web_fetch_tool(), Json{{"url", server.url("/slow")}, {"timeout_seconds", 1}});
    ASSERT_FALSE(result.content.empty());
    EXPECT_NE(result.content.front().text.find("[web_fetch error] Timeout"), std::string::npos);
}

TEST(CodingToolsTest, WebFetchAcceptsMixedCaseScheme)
{
    pi_test::FakeHttpServer server([](const std::string&) -> std::string
                                   { return "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"; });
    // LLM 可能输出大写开头的 scheme，大小写不敏感
    const std::string url = "Http://127.0.0.1:" + std::to_string(server.port()) + "/hello";
    const auto result = run_tool(web_fetch_tool(), Json{{"url", url}});
    ASSERT_FALSE(result.content.empty());
    EXPECT_NE(result.content.front().text.find("status: 200"), std::string::npos);
}

TEST(CodingToolsTest, WebFetchRejectsInvalidArguments)
{
    // max_chars 传字符串：不得抛异常（否则整轮对话失败），应返回错误文本
    const auto result =
        run_tool(web_fetch_tool(), Json{{"url", "http://127.0.0.1:1/"}, {"max_chars", "abc"}});
    ASSERT_FALSE(result.content.empty());
    EXPECT_NE(result.content.front().text.find("[web_fetch error] invalid arguments"),
              std::string::npos);
}

TEST(CodingToolsTest, WebFetchLiveInternet)
{
    if (!std::getenv("PI_LIVE_NET_TESTS"))
    {
        GTEST_SKIP() << "设置 PI_LIVE_NET_TESTS=1 运行真实联网验证（默认跳过，不进 CI）";
    }
    const auto result = run_tool(web_fetch_tool(), Json{{"url", "https://example.com"}});
    ASSERT_FALSE(result.content.empty());
    const auto& text = result.content.front().text;
    EXPECT_NE(text.find("status: 200"), std::string::npos);
    EXPECT_NE(text.find("Example Domain"), std::string::npos);
}

TEST(CodingToolsTest, MissingSearchKeyStopsBeforeConnecting)
{
    pi_test::FakeHttpServer server;
    WebSearchConfig config;
    config.baseUrl = server.base_url();
    const auto tools = make_coding_tools(".", config);
    const auto search = std::find_if(tools.begin(), tools.end(), [](const AgentTool& tool)
                                     { return tool.name == "web_search"; });
    ASSERT_NE(search, tools.end());
    const auto result = run_tool(*search, Json{{"query", "hello"}});
    ASSERT_FALSE(result.content.empty());
    EXPECT_NE(result.content.front().text.find("DEEPSEEK_SEARCH_API_KEY"), std::string::npos);
    EXPECT_TRUE(server.requests().empty());
}

TEST(CodingToolsTest, WebSearchSendsAuthenticatedJsonAndPreservesServerErrors)
{
    pi_test::ScopedEnvVar unrelated("DEEPSEEK_SEARCH_BASE_URL", "http://127.0.0.1:1");
    pi_test::FakeHttpServer server;
    WebSearchConfig config;
    config.baseUrl = server.base_url();
    config.apiKey = "test-key";
    const auto tools = make_coding_tools(".", config);
    const auto search = std::find_if(tools.begin(), tools.end(), [](const AgentTool& tool)
                                     { return tool.name == "web_search"; });
    ASSERT_NE(search, tools.end());
    server.set_handler([](const auto&, const auto&)
                       { return R"({"content":[{"type":"text","text":"result from server"}]})"; });
    const auto result = run_tool(*search, Json{{"query", "hello"}});
    ASSERT_FALSE(result.content.empty());
    EXPECT_NE(result.content.front().text.find("result from server"), std::string::npos);
    const auto requests = server.requests();
    ASSERT_EQ(requests.size(), 1u);
    const auto& request = requests.front();
    EXPECT_EQ(request.method, "POST");
    EXPECT_EQ(request.path, "/v1/messages");
    EXPECT_EQ(request.headers.at("x-api-key"), "test-key");
    EXPECT_EQ(request.headers.at("authorization"), "Bearer test-key");
    EXPECT_EQ(request.headers.at("anthropic-version"), "2023-06-01");
    EXPECT_EQ(Json::parse(request.body), build_web_search_request("hello", config));

    server.set_handler([](const auto&, const auto&)
                       { return R"({"error":{"message":"invalid credentials"}})"; });
    server.set_status(401);
    const auto error = run_tool(*search, Json{{"query", "hello"}});
    ASSERT_FALSE(error.content.empty());
    EXPECT_EQ(error.content.front().text, "[web_search error] invalid credentials");
}

TEST(CodingToolsTest, BuildWebSearchRequestDeclaresServerTool)
{
    WebSearchConfig config;
    const Json body = build_web_search_request("pi agent", config);
    EXPECT_EQ(body["model"], config.model);
    EXPECT_EQ(body["max_tokens"], config.maxTokens);
    EXPECT_EQ(body["thinking"]["type"], "disabled");
    ASSERT_TRUE(body["tools"].is_array());
    ASSERT_EQ(body["tools"].size(), 1u);
    EXPECT_EQ(body["tools"][0]["type"], "deepseek_web_search");
    EXPECT_EQ(body["tools"][0]["name"], "deepseek_web_search");
    EXPECT_FALSE(body["tools"][0].contains("max_uses"));  // 新工具不接受 max_uses
    ASSERT_TRUE(body["messages"].is_array());
    const std::string prompt = body["messages"][0]["content"][0]["text"].get<std::string>();
    EXPECT_NE(prompt.find("pi agent"), std::string::npos);
}

TEST(CodingToolsTest, MapDeepSeekSearchResponse)
{
    Json response;
    response["content"] = Json::array({
        Json{{"type", "server_tool_use"},
             {"name", "deepseek_web_search"},
             {"kind", "search"},
             {"input", Json{{"action", "search"}, {"queries", Json::array({"pi", "agent"})}}}},
        Json{{"type", "web_search_tool_result"},
             {"kind", "search"},
             {"content", Json::array({Json{{"type", "web_search_result"},
                                           {"url", "https://a.com/1"},
                                           {"title", "A"},
                                           {"snippet", "snippet a"},
                                           {"site_name", "A News"},
                                           {"page_age", "2026-01-02T03:04:05+00:00"}},
                                      Json{{"type", "web_search_result"},
                                           {"url", "https://b.com/2"},
                                           {"title", "B"},
                                           {"snippet", "snippet b"},
                                           {"site_name", nullptr},
                                           {"page_age", nullptr}}})}},
        // 重复 url：应按首次出现去重
        Json{{"type", "web_search_tool_result"},
             {"content", Json::array({Json{{"type", "web_search_result"},
                                           {"url", "https://a.com/1"},
                                           {"title", "A dup"}}})}},
    });

    const auto result = map_deepseek_search_response(response, 8);
    EXPECT_TRUE(result.error.empty());
    EXPECT_TRUE(result.content.empty());
    ASSERT_EQ(result.sources.size(), 2u);
    EXPECT_FALSE(result.truncated);
    EXPECT_EQ(result.sources[0].url, "https://a.com/1");
    EXPECT_EQ(result.sources[0].title, "A");
    EXPECT_EQ(result.sources[0].snippet, "snippet a");
    EXPECT_EQ(result.sources[0].publishedAt, "2026-01-02T03:04:05+00:00");
    EXPECT_EQ(result.sources[1].url, "https://b.com/2");
    EXPECT_EQ(result.sources[1].snippet, "snippet b");
    EXPECT_EQ(result.sources[1].publishedAt, "");  // null 不抛异常
}

TEST(CodingToolsTest, MapDeepSeekSearchResponseFallsBackToCitationSnippet)
{
    Json response;
    response["content"] = Json::array({
        Json{{"type", "web_search_tool_result"},
             {"content",
              Json::array({Json{
                  {"type", "web_search_result"}, {"url", "https://a.com"}, {"title", "A"}}})}},
        Json{{"type", "text"},
             {"text", "answer"},
             {"citations",
              Json::array({Json{{"url", "https://a.com"}, {"cited_text", "cited a"}}})}},
    });

    const auto result = map_deepseek_search_response(response, 8);
    ASSERT_EQ(result.sources.size(), 1u);
    EXPECT_EQ(result.sources[0].snippet, "cited a");
}

TEST(CodingToolsTest, MapDeepSeekSearchResponseTruncates)
{
    Json response;
    response["content"] = Json::array({Json{
        {"type", "web_search_tool_result"},
        {"content",
         Json::array(
             {Json{{"type", "web_search_result"}, {"url", "https://a.com"}, {"title", "A"}},
              Json{{"type", "web_search_result"}, {"url", "https://b.com"}, {"title", "B"}},
              Json{{"type", "web_search_result"}, {"url", "https://c.com"}, {"title", "C"}}})}}});

    const auto result = map_deepseek_search_response(response, 2);
    EXPECT_TRUE(result.error.empty());
    EXPECT_EQ(result.sources.size(), 2u);
    EXPECT_TRUE(result.truncated);
}

TEST(CodingToolsTest, MapDeepSeekSearchResponseReportsSearchError)
{
    Json response;
    response["content"] =
        Json::array({Json{{"type", "web_search_tool_result"},
                          {"content", Json::array({Json{{"type", "web_search_tool_result_error"},
                                                        {"error_code", "unavailable"}}})}}});
    const auto result = map_deepseek_search_response(response, 8);
    EXPECT_TRUE(result.sources.empty());
    EXPECT_NE(result.error.find("web search failed: unavailable"), std::string::npos);
}

TEST(CodingToolsTest, MapDeepSeekSearchResponseFallsBackToAnswer)
{
    // 模型没有联网（只给正文）时，把正文当结果内容返回，而不是报错
    Json response;
    response["content"] = Json::array({Json{{"type", "text"}, {"text", "Paris is the capital"}},
                                       Json{{"type", "text"}, {"text", " of France."}}});
    const auto result = map_deepseek_search_response(response, 8);
    EXPECT_TRUE(result.error.empty());
    EXPECT_TRUE(result.sources.empty());
    EXPECT_EQ(result.content, "Paris is the capital of France.");
}

TEST(CodingToolsTest, MapDeepSeekSearchResponseWithoutResultsIsError)
{
    Json response;
    response["content"] = Json::array({Json{{"type", "text"}, {"text", "   "}}});
    const auto result = map_deepseek_search_response(response, 8);
    EXPECT_FALSE(result.error.empty());
    EXPECT_NE(result.error.find("did not run a web search"), std::string::npos);

    const auto empty = map_deepseek_search_response(Json::object(), 8);
    EXPECT_FALSE(empty.error.empty());
    EXPECT_NE(empty.error.find("unprocessable"), std::string::npos);
}

TEST(CodingToolsTest, FormatSearchOutput)
{
    WebSearchResult result;
    WebSearchSource a;
    a.url = "https://a.com";
    a.title = "A Title";
    a.snippet = "snippet a";
    a.publishedAt = "2 days ago";
    WebSearchSource b;
    b.url = "https://b.com";
    b.snippet = "snippet b";  // 无标题 → hostname 兜底
    result.sources = {a, b};
    result.truncated = true;

    const std::string text = format_search_output(result);
    EXPECT_NE(text.find("- [A Title](https://a.com) — snippet a (2 days ago)"), std::string::npos);
    EXPECT_NE(text.find("- [b.com](https://b.com) — snippet b"), std::string::npos);
    EXPECT_NE(text.find("Showing the first 2 sources"), std::string::npos);
    EXPECT_NE(text.find("Cite the relevant URLs"), std::string::npos);
}

TEST(CodingToolsTest, FormatSearchOutputNoResults)
{
    WebSearchResult result;  // 空 sources 且无 answer
    const std::string text = format_search_output(result);
    EXPECT_NE(text.find("No results found."), std::string::npos);
}

}  // namespace
}  // namespace pi
