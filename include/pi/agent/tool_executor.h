#pragma once

#include "pi/agent/types.h"

namespace pi
{

struct ExecutedToolBatch
{
    std::vector<Message> messages;
    bool terminate = false;
};

/** 工具结束事件按完成顺序发出，返回消息仍按模型调用顺序排列。 */
ExecutedToolBatch execute_tool_calls(const std::vector<AgentTool>& tools,
                                     const std::vector<ContentBlock>& tool_calls,
                                     const AgentEventSink& emit,
                                     const std::shared_ptr<std::atomic<bool>>& signal);

}  // namespace pi
