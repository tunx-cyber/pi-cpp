#include "pi/ai/openai_mini.h"

#include <gtest/gtest.h>

namespace
{
class RecordingHttpClient : public openai::HttpClient
{
   public:
    openai::HttpRequest last_request;
    std::vector<std::string> chunks{"data:\nd", "ata: hello\n\n"};

    openai::HttpResponse request(const openai::HttpRequest& request) override
    {
        last_request = request;
        last_request.on_chunk = {};
        for (const auto& chunk : chunks) request.on_chunk(chunk.data(), chunk.size());
        return {200, {}, {}};
    }
};

TEST(OpenAiMiniTest, SerializesVisionContentForChatCompletionsAndUsesSharedSseParser)
{
    auto http = std::make_unique<RecordingHttpClient>();
    auto* recorded = http.get();
    openai::OpenAIClient client({}, std::move(http));
    openai::ChatCompletionRequest request;
    request.model = "vision-model";
    openai::ChatMessage message;
    message.role = "user";
    openai::ChatMessageContent image;
    image.type = openai::ChatMessageContent::Type::Image;
    image.image_url = "data:image/png;base64,AAAA";
    message.content.push_back(image);
    request.messages.push_back(message);
    std::vector<std::string> events;
    client.chat().completions().stream(request,
                                       [&](const openai::ServerSentEvent& event)
                                       {
                                           events.push_back(event.data);
                                           return true;
                                       });
    const auto body = openai::json::parse(recorded->last_request.body);
    EXPECT_EQ(recorded->last_request.url, "https://api.openai.com/v1/chat/completions");
    EXPECT_EQ(body["messages"][0]["content"][0],
              (openai::json{{"type", "image_url"}, {"image_url", {{"url", image.image_url}}}}));
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0], "\nhello");
}

TEST(OpenAiMiniTest, PreservesSseFieldsAcrossChunksAndFlushesTrailingEvent)
{
    auto http = std::make_unique<RecordingHttpClient>();
    http->chunks = {"event: delta\r\nid: 4", "2\r\ndata: text"};
    openai::OpenAIClient client({}, std::move(http));
    std::vector<pi::SseEvent> events;
    client.chat().completions().stream({},
                                       [&](const pi::SseEvent& event)
                                       {
                                           events.push_back(event);
                                           return true;
                                       });

    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].id, "42");
    EXPECT_EQ(events[0].event, "delta");
    EXPECT_EQ(events[0].data, "text");
    EXPECT_EQ(events[0].rawLines,
              (std::vector<std::string>{"event: delta", "id: 42", "data: text"}));
}

TEST(OpenAiMiniTest, StoppingSkipsRemainingEventsAndPendingTail)
{
    auto http = std::make_unique<RecordingHttpClient>();
    http->chunks = {"data: first\n\ndata: second\n\ndata: par", "tial\n\ndata: last"};
    openai::OpenAIClient client({}, std::move(http));
    std::vector<std::string> events;
    client.chat().completions().stream({},
                                       [&](const pi::SseEvent& event)
                                       {
                                           events.push_back(event.data);
                                           return false;
                                       });
    EXPECT_EQ(events, (std::vector<std::string>{"first"}));
}
}  // namespace
