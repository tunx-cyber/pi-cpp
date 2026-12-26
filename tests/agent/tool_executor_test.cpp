#include "pi/agent/tool_executor.h"

#include <gtest/gtest.h>

#include <thread>

namespace pi
{
namespace
{

TEST(ToolExecutorTest, BothModesKeepErrorsLocalAndPublishEventsOnCallerThread)
{
    AgentTool tool;
    tool.name = "test";
    tool.parameters = Json{{"type", "object"}};
    tool.execute = [](const std::string& id, const Json&, const auto&) -> ToolResult
    {
        if (id == "bad") throw 1;
        ToolResult result;
        result.terminate = true;
        result.details = Json{{"id", id}};
        return result;
    };
    ContentBlock bad;
    bad.type = BlockType::ToolCall;
    bad.name = tool.name;
    bad.id = "bad";
    ContentBlock good = bad;
    good.id = "good";
    const auto caller = std::this_thread::get_id();
    for (const auto mode : {ToolExecutionMode::Sequential, ToolExecutionMode::Parallel})
    {
        tool.executionMode = mode;
        std::vector<std::string> event_order;
        const auto batch = execute_tool_calls(
            {tool}, {bad, good},
            [&](const AgentEvent& event)
            {
                EXPECT_EQ(std::this_thread::get_id(), caller);
                if (event.type == AgentEvent::Type::ToolExecutionStart)
                    event_order.push_back("start " + event.toolCallId);
                if (event.type == AgentEvent::Type::MessageEnd)
                    event_order.push_back("message " + event.message.toolCallId);
            },
            nullptr);
        ASSERT_EQ(batch.messages.size(), 2u);
        EXPECT_FALSE(batch.terminate);
        EXPECT_TRUE(batch.messages[0].isError);
        EXPECT_EQ(batch.messages[0].text_content(), "Unknown tool exception");
        EXPECT_FALSE(batch.messages[1].isError);
        EXPECT_EQ(batch.messages[1].details.at("id"), "good");
        if (mode == ToolExecutionMode::Sequential)
            EXPECT_EQ(event_order, (std::vector<std::string>{"start bad", "message bad",
                                                             "start good", "message good"}));
        else
            EXPECT_EQ(event_order, (std::vector<std::string>{"start bad", "start good",
                                                             "message bad", "message good"}));
    }
}

}  // namespace
}  // namespace pi
