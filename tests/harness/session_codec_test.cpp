#include "pi/harness/session_codec.h"

#include <gtest/gtest.h>

namespace pi
{
namespace
{

TEST(SessionCodecTest, MessageSerializationRoundTripAllBlockTypes)
{
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.model = "m";
    assistant.provider = "p";
    assistant.api = "a";
    assistant.stopReason = StopReason::ToolUse;
    assistant.usage.input = 1;
    assistant.usage.output = 2;
    assistant.usage.cacheRead = 3;
    assistant.usage.cacheWrite = 4;
    assistant.usage.totalTokens = 10;

    ContentBlock thinking;
    thinking.type = BlockType::Thinking;
    thinking.thinking = "deep thought";
    thinking.thinkingSignature = "reasoning_content";
    ContentBlock call;
    call.type = BlockType::ToolCall;
    call.id = "call_1";
    call.name = "bash";
    call.arguments = Json{{"command", "ls -la"}};
    ContentBlock text;
    text.type = BlockType::Text;
    text.text = "text here";
    ContentBlock image;
    image.type = BlockType::Image;
    image.mimeType = "image/png";
    image.data = "aGk=";
    assistant.content = {thinking, call, text, image};

    const Json wire = message_to_session_json(assistant);
    const Message restored = message_from_session_json(wire);

    EXPECT_EQ(restored.stopReason, StopReason::ToolUse);
    ASSERT_EQ(restored.content.size(), 4u);
    EXPECT_EQ(restored.content[0].type, BlockType::Thinking);
    EXPECT_EQ(restored.content[0].thinking, "deep thought");
    EXPECT_EQ(restored.content[1].type, BlockType::ToolCall);
    EXPECT_EQ(restored.content[1].arguments["command"], "ls -la");
    EXPECT_EQ(restored.content[2].type, BlockType::Text);
    EXPECT_EQ(restored.content[3].type, BlockType::Image);
    EXPECT_EQ(restored.content[3].data, image.data);
    EXPECT_EQ(restored.content[3].mimeType, image.mimeType);
    EXPECT_EQ(restored.usage.input, 1);
    EXPECT_EQ(restored.usage.totalTokens, 10);
}

TEST(SessionCodecTest, PreservesJsonlEntryFields)
{
    const auto entries = Json::parse(R"([
        {"type":"message","message":{"role":"toolResult","toolCallId":"tc1","toolName":"read","isError":false,"timestamp":1,"details":{"ok":true},"content":[{"type":"text","text":"ok"}]}},
        {"type":"thinking_level_change","thinkingLevel":"high"},
        {"type":"model_change","provider":"p","modelId":"m"},
        {"type":"active_tools_change","activeToolNames":["read","bash"]},
        {"type":"compaction","summary":"summary","firstKeptEntryId":"a","tokensBefore":42,"details":{"readFiles":["doc"]},"fromHook":true}
    ])");
    for (auto wire : entries)
    {
        wire["id"] = "b";
        wire["timestamp"] = "2026-03-10T00:00:00.000Z";
        wire["parentId"] = wire["type"] == "message" ? Json(nullptr) : Json("a");
        const auto entry = session_entry_from_json(wire, "test.jsonl", 2);
        EXPECT_EQ(session_entry_to_json(entry), wire);
    }
}

TEST(SessionCodecTest, InvalidFieldTypesIncludeFileAndLine)
{
    const Json wire{
        {"type", "message"}, {"id", "a"}, {"timestamp", "time"}, {"message", {{"role", 42}}}};
    try
    {
        session_entry_from_json(wire, "broken.jsonl", 17);
        FAIL() << "Expected a session error";
    }
    catch (const SessionError& error)
    {
        EXPECT_EQ(error.code, SessionErrorCode::InvalidEntry);
        EXPECT_NE(error.message.find("broken.jsonl: line 17"), std::string::npos);
    }
}

}  // namespace
}  // namespace pi
