#include "pi/app/agent_session.h"

#include <gtest/gtest.h>

#include <cstdlib>

#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>

#include "pi/ai/model_registry.h"
#include "test_utils/fake_http_server.h"

namespace pi
{
namespace
{

/** 临时清除环境变量（析构时恢复）。 */
class ScopedEnvVar
{
   public:
    explicit ScopedEnvVar(const char* name) : name_(name)
    {
        if (const char* value = std::getenv(name)) old_ = std::string(value);
        unsetenv(name);
    }
    ~ScopedEnvVar()
    {
        if (old_)
            setenv(name_.c_str(), old_->c_str(), 1);
        else
            unsetenv(name_.c_str());
    }

   private:
    std::string name_;
    std::optional<std::string> old_;
};

/** 临时切换 cwd（避免读到仓库根目录的 .env）。 */
class ScopedCurrentPath
{
   public:
    explicit ScopedCurrentPath(const std::filesystem::path& path)
        : old_(std::filesystem::current_path())
    {
        std::filesystem::current_path(path);
    }
    ~ScopedCurrentPath()
    {
        std::error_code ec;
        std::filesystem::current_path(old_, ec);
    }

   private:
    std::filesystem::path old_;
};

/** 临时 HOME（避免测试读到/写入真实的 ~/.pi-cpp）。 */
class ScopedHome
{
   public:
    ScopedHome()
    {
        char path[] = "/tmp/pi_agent_session_home_XXXXXX";
        if (mkdtemp(path) == nullptr) return;
        root_ = path;
        if (const char* old = std::getenv("HOME")) old_ = std::string(old);
        setenv("HOME", root_.c_str(), 1);
    }
    const std::string& path() const { return root_; }
    ~ScopedHome()
    {
        if (old_)
            setenv("HOME", old_->c_str(), 1);
        else
            unsetenv("HOME");
        if (!root_.empty()) std::filesystem::remove_all(root_);
    }

   private:
    std::string root_;
    std::optional<std::string> old_;
};

TEST(AgentSessionModelsTest, ListsModelsFromOpenAiCompatibleEndpoint)
{
    pi_test::FakeHttpServer server;
    server.set_handler(
        [](const std::string&, const std::map<std::string, std::string>&)
        { return std::string(R"({"object":"list","data":[{"id":"model-a"},{"id":"model-b"}]})"); });

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd");

    const auto list = session.list_models();
    ASSERT_TRUE(list.error.empty()) << list.error;
    ASSERT_EQ(list.models.size(), 2U);
    EXPECT_EQ(list.models[0].id, "model-a");
    EXPECT_EQ(list.models[1].id, "model-b");

    const auto requests = server.requests();
    ASSERT_EQ(requests.size(), 1U);
    EXPECT_EQ(requests[0].path, "/v1/models");
}

TEST(AgentSessionModelsTest, ReportsEndpointFailureWithoutThrowing)
{
    pi_test::FakeHttpServer server;
    server.set_handler([](const std::string&, const std::map<std::string, std::string>&)
                       { return std::string(R"({"error":{"message":"service unavailable"}})"); });
    server.set_status(503);

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd");

    const auto list = session.list_models();
    EXPECT_TRUE(list.models.empty());
    EXPECT_EQ(list.error, "service unavailable");
}

TEST(AgentSessionModelsTest, ResolvesDefaultModelFromEndpoint)
{
    pi_test::FakeHttpServer server;
    server.set_handler(
        [](const std::string&, const std::map<std::string, std::string>&)
        { return std::string(R"({"object":"list","data":[{"id":"model-a"},{"id":"model-b"}]})"); });

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd");
    session.new_session();

    // 未配置模型 → 默认模型 = GET /models 返回的第一个模型
    std::string error;
    ASSERT_TRUE(session.ensure_model(&error)) << error;
    EXPECT_EQ(session.model().id, "model-a");

    // 每次 ensure_model 都探测端点：模型仍在列表里就保留，且不产生切换提示
    std::string notice;
    ASSERT_TRUE(session.ensure_model(&error, &notice)) << error;
    EXPECT_EQ(session.model().id, "model-a");
    EXPECT_TRUE(notice.empty());
    EXPECT_EQ(server.requests().size(), 2U);
}

TEST(AgentSessionModelsTest, SkipsNonChatModelsWhenPickingDefault)
{
    // 端点把语音/向量模型排在前面时，默认模型应选第一个对话模型
    pi_test::FakeHttpServer server;
    server.set_handler(
        [](const std::string&, const std::map<std::string, std::string>&)
        {
            return std::string(
                R"({"object":"list","data":[{"id":"mimo-v2.5-asr"},{"id":"mimo-v2.5-tts"},)"
                R"({"id":"Embed-V1"},{"id":"mimo-v2.6-flash"}]})");
        });

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-nonchat");
    session.new_session();

    std::string error;
    ASSERT_TRUE(session.ensure_model(&error)) << error;
    EXPECT_EQ(session.model().id, "mimo-v2.6-flash");
}

TEST(AgentSessionModelsTest, KeepsConfiguredModelWhenEndpointListsIt)
{
    // 换 baseUrl 后旧模型（deepseek-flash）不在新端点列表里：改用端点第一个模型并提示
    pi_test::FakeHttpServer server;
    server.set_handler(
        [](const std::string&, const std::map<std::string, std::string>&)
        {
            return std::string(
                R"({"object":"list","data":[{"id":"mimo-v2.5"},{"id":"deepseek-flash"}]})");
        });

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.model = "deepseek-flash";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-switch");
    session.new_session();
    ASSERT_EQ(session.model().id, "deepseek-flash");

    std::string error;
    std::string notice;
    ASSERT_TRUE(session.ensure_model(&error, &notice)) << error;
    EXPECT_EQ(session.model().id, "deepseek-flash");  // 仍在列表里 → 保留
    EXPECT_TRUE(notice.empty());
}

TEST(AgentSessionModelsTest, NotifiesWhenConfiguredModelMissingFromEndpoint)
{
    pi_test::FakeHttpServer server;
    server.set_handler(
        [](const std::string&, const std::map<std::string, std::string>&) {
            return std::string(
                R"({"object":"list","data":[{"id":"mimo-v2.5"},{"id":"mimo-v2.5-pro"}]})");
        });

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.model = "deepseek-flash";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-missing");
    session.new_session();

    std::string error;
    std::string notice;
    ASSERT_TRUE(session.ensure_model(&error, &notice)) << error;
    EXPECT_EQ(session.model().id, "mimo-v2.5");
    EXPECT_NE(notice.find("deepseek-flash"), std::string::npos) << notice;
    EXPECT_NE(notice.find("mimo-v2.5"), std::string::npos) << notice;
}

TEST(AgentSessionModelsTest, KeepsConfiguredModelWhenEndpointIsUnavailable)
{
    pi_test::FakeHttpServer server;
    server.set_handler([](const std::string&, const std::map<std::string, std::string>&)
                       { return std::string(R"({"error":{"message":"service unavailable"}})"); });
    server.set_status(503);

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.model = "model-a";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-offline");
    session.new_session();

    std::string error;
    std::string notice;
    EXPECT_TRUE(session.ensure_model(&error, &notice));
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(notice.empty());
    EXPECT_EQ(session.model().id, "model-a");
}

TEST(AgentSessionModelsTest, EnsureModelReportsEndpointFailure)
{
    pi_test::FakeHttpServer server;
    server.set_handler([](const std::string&, const std::map<std::string, std::string>&)
                       { return std::string(R"({"error":{"message":"service unavailable"}})"); });
    server.set_status(503);

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd");
    session.new_session();

    std::string error;
    EXPECT_FALSE(session.ensure_model(&error));
    EXPECT_NE(error.find("service unavailable"), std::string::npos) << error;
    EXPECT_TRUE(session.model().id.empty());
}

TEST(AgentSessionModelsTest, RemoteModelInheritsFamilyCapabilities)
{
    // 端点只返回 id：默认模型仍应带上 reasoning/thinking 映射，而不是被当成纯文本模型
    pi_test::FakeHttpServer server;
    server.set_handler(
        [](const std::string&, const std::map<std::string, std::string>&)
        { return std::string(R"({"object":"list","data":[{"id":"deepseek-flash"}]})"); });

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-family");
    session.new_session();

    std::string error;
    ASSERT_TRUE(session.ensure_model(&error)) << error;
    EXPECT_EQ(session.model().id, "deepseek-flash");
    // 只继承 reasoning/thinking 映射元数据；是否"支持"由真实请求决定
    EXPECT_TRUE(session.model().reasoning);
    EXPECT_FALSE(session.model().thinkingLevelMap.empty());
}

TEST(AgentSessionModelsTest, SubagentUsesCurrentModelAndThinkingAfterSwitchAndResume)
{
    ScopedHome home;
    pi_test::FakeHttpServer server;
    server.set_handler(
        [turn = 0](const auto&, const auto&) mutable
        {
            if (turn++ % 3 == 0)
            {
                return pi_test::sse_data(
                    R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"task","function":{"name":"subagent","arguments":"{\"prompt\":\"child\"}"}}]},"finish_reason":"tool_calls"}]})");
            }
            return pi_test::sse_data(
                R"({"choices":[{"index":0,"delta":{"content":"ok"},"finish_reason":"stop"}]})");
        });

    Settings settings;
    settings.model = "deepseek-v4-flash";
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.sessionsRoot = home.path() + "/sessions";
    AgentSession session(settings, home.path());
    session.new_session();
    session.set_tools({});
    const auto first = session.current_session_id();
    session.set_model("deepseek-v4-pro");
    session.set_thinking(ThinkingLevel::High);
    session.prompt("first");

    session.new_session();
    session.set_model("deepseek-v4-flash");
    session.set_thinking(ThinkingLevel::Off);
    session.set_tools({});
    ASSERT_TRUE(session.resume_by_id(first));
    session.prompt("resumed");

    const auto requests = server.requests();
    ASSERT_EQ(requests.size(), 6u);
    // 每轮有父请求、子请求、父请求三个步骤。
    for (const auto& request : requests)
    {
        const auto body = Json::parse(request.body);
        EXPECT_EQ(body.at("model"), "deepseek-v4-pro");
        EXPECT_EQ(body.value("reasoning_effort", ""), "high");
    }
}

TEST(AgentSessionModelsTest, InjectsSkillsIntoSystemPrompt)
{
    // ~/.pi-cpp/skills 下的 SKILL.md 必须进入 system prompt，模型才"看得到"技能
    ScopedHome home;
    const auto skill_dir = std::filesystem::path(home.path()) / ".pi-cpp" / "skills" / "demo";
    std::filesystem::create_directories(skill_dir);
    {
        std::ofstream file(skill_dir / "SKILL.md");
        file << "---\nname: demo\ndescription: Demo skill\n---\n\nDo the demo.\n";
    }

    Settings settings;
    settings.baseUrl = "http://127.0.0.1:1";  // 已有模型，不会请求端点
    settings.model = "deepseek-v4-pro";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-skills");
    session.new_session();

    const std::string prompt = session.system_prompt();
    EXPECT_NE(prompt.find("<available_skills>"), std::string::npos);
    EXPECT_NE(prompt.find("<name>demo</name>"), std::string::npos);
    EXPECT_NE(prompt.find("Demo skill"), std::string::npos);
}

TEST(AgentSessionModelsTest, NewSessionStartsFreshTranscript)
{
    // /clear 走 new_session：必须换新会话文件并清空 transcript
    ScopedHome home;
    Settings settings;
    settings.baseUrl = "http://127.0.0.1:1";
    settings.model = "deepseek-v4-pro";
    settings.sessionsRoot = "/tmp/pi-agent-session-test-sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-clear");
    session.new_session();
    const std::string first = session.current_session_id();
    EXPECT_FALSE(first.empty());

    session.new_session();
    EXPECT_NE(session.current_session_id(), first);
    EXPECT_TRUE(session.messages().empty());
}

TEST(AgentSessionModelsTest, DoesNotWriteSettingsJson)
{
    // settings.json 已废弃：切换模型 / thinking 只写会话 JSONL，不再落配置文件
    ScopedHome home;
    ScopedEnvVar pi_model("PI_MODEL");
    ScopedCurrentPath cwd(home.path());

    pi_test::FakeHttpServer server;
    server.set_handler([](const std::string&, const std::map<std::string, std::string>&)
                       { return std::string(R"({"object":"list","data":[{"id":"model-a"}]})"); });

    Settings settings;
    settings.baseUrl = server.base_url();
    settings.apiKey = "test-key";
    settings.sessionsRoot = home.path() + "/sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-autopersist");
    session.new_session();

    std::string error;
    ASSERT_TRUE(session.ensure_model(&error)) << error;
    session.set_thinking(ThinkingLevel::High);
    session.set_model("model-b");

    EXPECT_FALSE(
        std::filesystem::exists(std::filesystem::path(home.path()) / ".pi-cpp" / "settings.json"));
}

TEST(AgentSessionModelsTest, ThinkingLevelIsNotClampedByModel)
{
    // 不再根据模型能力过滤 thinking：用户选什么就用什么，真实请求失败时报错
    ScopedHome home;
    Settings settings;
    settings.baseUrl = "http://127.0.0.1:1";
    settings.model = "deepseek-v4-pro";
    settings.sessionsRoot = home.path() + "/sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-thinking-noclamp");
    session.new_session();

    session.set_thinking(ThinkingLevel::Medium);
    EXPECT_EQ(session.thinking_level(), ThinkingLevel::Medium);

    // 切换模型也不回退/校准
    session.set_model("deepseek-v4-flash");
    EXPECT_EQ(session.thinking_level(), ThinkingLevel::Medium);
}

TEST(AgentSessionModelsTest, SetThinkingKeepsCurrentModel)
{
    // 没有 cwd 持久化了：先 /model 再 /thinking 不能把当前模型改回去
    ScopedHome home;
    Settings settings;
    settings.baseUrl = "http://127.0.0.1:1";  // 已有模型，不会请求端点
    settings.model = "deepseek-flash";
    settings.sessionsRoot = home.path() + "/sessions";
    AgentSession session(settings, "/tmp/pi-agent-session-test-cwd-thinking");
    session.new_session();
    session.set_model("model-x");
    session.set_thinking(ThinkingLevel::Off);

    EXPECT_EQ(session.model().id, "model-x");
    EXPECT_EQ(session.thinking_level(), ThinkingLevel::Off);
}

}  // namespace
}  // namespace pi
