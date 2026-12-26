#include "pi/ai/model_registry.h"

#include <gtest/gtest.h>

#include "test_utils/fake_http_server.h"

namespace pi
{
namespace
{

TEST(ModelRegistryTest, HasDeepseekModels)
{
    const auto flash = get_model("deepseek-v4-flash");
    ASSERT_TRUE(flash.has_value());
    EXPECT_EQ(flash->provider, "deepseek");
    EXPECT_EQ(flash->baseUrl, "https://api.deepseek.com");
    EXPECT_TRUE(flash->reasoning);
    EXPECT_EQ(flash->contextWindow, 1000000);
    EXPECT_EQ(flash->maxTokens, 384000);

    const auto pro = get_model("deepseek-v4-pro");
    ASSERT_TRUE(pro.has_value());
    EXPECT_EQ(pro->provider, flash->provider);
    EXPECT_TRUE(pro->reasoning);
}

TEST(ModelRegistryTest, UnknownModelReturnsNullopt)
{
    EXPECT_FALSE(get_model("does-not-exist").has_value());
}

TEST(ModelRegistryTest, ResolvesExactIdBeforeApplyingEndpointTemplate)
{
    const auto model = resolve_model_info("deepseek-v4-pro", "https://proxy.example/v1");
    EXPECT_EQ(model.name, "DeepSeek V4 Pro");
    EXPECT_EQ(model.baseUrl, "https://api.deepseek.com");
}

TEST(ModelRegistryTest, InheritsCapabilitiesWithoutReplacingRemoteIdOrEndpoint)
{
    const auto model = resolve_model_info("deepseek-flash", "https://proxy.example/v1");
    EXPECT_EQ(model.id, "deepseek-flash");
    EXPECT_EQ(model.name, model.id);
    EXPECT_EQ(model.baseUrl, "https://proxy.example/v1");
    EXPECT_EQ(model.provider, "deepseek");
    EXPECT_TRUE(model.reasoning);
    EXPECT_EQ(model.thinkingLevelMap.at(ThinkingLevel::Xhigh), "max");
}

TEST(ModelRegistryTest, ResolvesUnknownIdWithCustomDefaults)
{
    const auto model = resolve_model_info("local-chat", "http://localhost:11434/v1");
    EXPECT_EQ(model.id, "local-chat");
    EXPECT_EQ(model.provider, "custom");
    EXPECT_EQ(model.api, "openai-completions");
    EXPECT_EQ(model.baseUrl, "http://localhost:11434/v1");
    EXPECT_FALSE(model.reasoning);
    EXPECT_TRUE(model.supports_images());
    EXPECT_EQ(model.contextWindow, 131072);
    EXPECT_EQ(model.maxTokens, 32768);
}

TEST(ModelRegistryTest, InfersFamilyTemplateFromModelId)
{
    // GET /models 只返回 id：deepseek-flash 应继承 deepseek 家族的能力（含思考支持）
    const auto model = find_model_template("deepseek-flash", "https://proxy.example/v1");
    ASSERT_TRUE(model.has_value());
    EXPECT_EQ(model->provider, "deepseek");
    EXPECT_TRUE(model->reasoning);
    EXPECT_EQ(model->contextWindow, 1000000);
    // thinking 映射随家族继承（high→"high"、xhigh→"max"），但不再做"支持与否"判定
    ASSERT_TRUE(model->thinkingLevelMap.count(ThinkingLevel::High) > 0);
    EXPECT_EQ(model->thinkingLevelMap.at(ThinkingLevel::High), std::optional<std::string>("high"));
}

TEST(ModelRegistryTest, InfersFamilyTemplateFromEndpointHost)
{
    // id 看不出家族时，按端点 host 推断（同一个服务商共享能力）
    const auto model = find_model_template("my-endpoint-model", "https://api.deepseek.com/v1");
    ASSERT_TRUE(model.has_value());
    EXPECT_EQ(model->provider, "deepseek");
}

TEST(ModelRegistryTest, PrefersClosestFamilyMember)
{
    const auto model = find_model_template("deepseek-v4-pro-2025", "https://proxy.example/v1");
    ASSERT_TRUE(model.has_value());
    EXPECT_EQ(model->id, "deepseek-v4-pro");
}

TEST(ModelRegistryTest, UnknownFamilyHasNoTemplate)
{
    EXPECT_FALSE(find_model_template("qwen2.5-coder", "http://localhost:11434/v1").has_value());
    // 只共享字母前缀不算同一家族（缺分隔符）
    EXPECT_FALSE(find_model_template("deepseekxyz", "http://localhost:11434/v1").has_value());
}

TEST(ModelRegistryTest, ModelsAreEqual)
{
    const auto a = get_model("deepseek-v4-flash");
    const auto b = get_model("deepseek-v4-flash");
    const auto c = get_model("deepseek-v4-pro");
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(c.has_value());
    EXPECT_TRUE(models_are_equal(*a, *b));
    EXPECT_FALSE(models_are_equal(*a, *c));
}

TEST(ModelListTest, ParsesOpenAiCompatibleResponse)
{
    const std::string body = R"({
        "object": "list",
        "data": [
            {"id": "deepseek-chat", "object": "model", "owned_by": "deepseek", "created": 1700000000},
            {"id": "deepseek-reasoner", "object": "model", "owned_by": "deepseek"},
            {"id": "deepseek-chat", "object": "model"}
        ]
    })";

    const auto result = parse_model_list_response(200, body);
    ASSERT_TRUE(result.error.empty());
    ASSERT_EQ(result.models.size(), 2U);
    EXPECT_EQ(result.models[0].id, "deepseek-chat");
    EXPECT_EQ(result.models[0].ownedBy, "deepseek");
    EXPECT_EQ(result.models[0].created, 1700000000);
    EXPECT_EQ(result.models[1].id, "deepseek-reasoner");
}

TEST(ModelListTest, SkipsMalformedEntriesButKeepsOrder)
{
    const std::string body = R"({"data":[
        {"id":"b"},
        {"id":""},
        {"not_id":"x"},
        "plain-string",
        {"id":7},
        {"id":"a"}
    ]})";
    const auto result = parse_model_list_response(200, body);
    ASSERT_TRUE(result.error.empty());
    ASSERT_EQ(result.models.size(), 2U);
    EXPECT_EQ(result.models[0].id, "b");
    EXPECT_EQ(result.models[1].id, "a");
}

TEST(ModelListTest, AcceptsEmptyModelList)
{
    const auto result = parse_model_list_response(200, R"({"object":"list","data":[]})");
    EXPECT_TRUE(result.error.empty());
    EXPECT_TRUE(result.models.empty());
}

TEST(ModelListTest, ReportsHttpErrorWithServerMessage)
{
    const auto result =
        parse_model_list_response(401, R"({"error":{"message":"invalid api key"}})");
    EXPECT_TRUE(result.models.empty());
    EXPECT_EQ(result.error, "invalid api key");
}

TEST(ModelListTest, AcceptsAlternateErrorShapesAndIgnoresInvalidMessages)
{
    EXPECT_EQ(parse_model_list_response(400, R"({"error":"bad request"})").error, "bad request");
    EXPECT_EQ(parse_model_list_response(403, R"({"message":"denied"})").error, "denied");
    EXPECT_EQ(parse_model_list_response(500, R"({"error":{"message":null}})").error, "HTTP 500");
}

TEST(ModelListTest, ReportsInvalidResponseShape)
{
    EXPECT_EQ(parse_model_list_response(200, "not json").error, "响应不是合法 JSON");
    EXPECT_EQ(parse_model_list_response(200, R"({"object":"list"})").error,
              "响应缺少 data 数组（不是 OpenAI 兼容的 /models 响应）");
}

TEST(ModelListTest, RequestsModelsEndpointWithBearerToken)
{
    pi_test::FakeHttpServer server;
    server.set_handler(
        [](const std::string&, const std::map<std::string, std::string>&)
        { return std::string(R"({"object":"list","data":[{"id":"m-one"},{"id":"m-two"}]})"); });

    const auto result =
        list_remote_models(server.base_url(), "secret-key", std::chrono::milliseconds(5000));
    ASSERT_TRUE(result.error.empty()) << result.error;
    ASSERT_EQ(result.models.size(), 2U);
    EXPECT_EQ(result.models[0].id, "m-one");
    EXPECT_EQ(result.models[1].id, "m-two");

    const auto requests = server.requests();
    ASSERT_EQ(requests.size(), 1U);
    EXPECT_EQ(requests[0].method, "GET");
    EXPECT_EQ(requests[0].path, "/v1/models");
    const auto auth = requests[0].headers.find("Authorization");
    ASSERT_NE(auth, requests[0].headers.end());
    EXPECT_EQ(auth->second, "Bearer secret-key");
}

TEST(ModelListTest, SurfacesHttpFailureAsError)
{
    pi_test::FakeHttpServer server;
    server.set_handler([](const std::string&, const std::map<std::string, std::string>&)
                       { return std::string(R"({"error":{"message":"bad key"}})"); });
    // set_handler 会把状态重置为 200，状态需在 handler 之后设置
    server.set_status(401);

    const auto result =
        list_remote_models(server.base_url(), "secret-key", std::chrono::milliseconds(5000));
    EXPECT_TRUE(result.models.empty());
    EXPECT_EQ(result.error, "bad key");
}

}  // namespace
}  // namespace pi
