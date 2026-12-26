#pragma once

#include <utility>

#include "pi/agent/types.h"

namespace pi
{

/** 将返回字符串的内置工具适配为单个文本块，保留取消信号和异常传播。 */
template <typename Execute>
AgentTool make_text_tool(std::string name, std::string description, Json parameters,
                         Execute execute)
{
    AgentTool tool;
    tool.name = std::move(name);
    tool.description = std::move(description);
    tool.parameters = std::move(parameters);
    tool.execute = [execute = std::move(execute)](
                       const std::string&, const Json& args,
                       const std::shared_ptr<std::atomic<bool>>& signal) -> ToolResult
    {
        ToolResult result;
        auto& block = result.content.emplace_back();
        block.type = BlockType::Text;
        block.text = execute(args, signal);
        return result;
    };
    return tool;
}

}  // namespace pi
