#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pi/agent/types.h"
#include "pi/ai/transport_adapter.h"
#include "pi/ai/types.h"

namespace pi
{

/** 子 agent 工具配置。 */
struct SubagentToolOptions
{
    ModelInfo model;
    std::optional<ThinkingLevel> thinkingLevel;
    std::string systemPrompt;
    std::vector<AgentTool> tools;
    std::shared_ptr<TransportAdapter> transport;
    std::function<std::optional<std::string>(const std::string& provider)> getApiKey;
    int maxTurns = 20;
    int maxNestingDepth = 2;
    // 工具执行时读取父会话快照。显式指定的 model 和 thinkingLevel 分别优先。
    std::function<std::pair<ModelInfo, ThinkingLevel>()> getParentSettings;
};

/**
 * 子 agent 工具：在父工具线程上内嵌独立 Agent，结果包成 <subagent> 文本块。
 * 执行时读取父会话配置，转发取消信号并限制深度和轮次。
 */
AgentTool make_subagent_tool(SubagentToolOptions options);

}  // namespace pi
