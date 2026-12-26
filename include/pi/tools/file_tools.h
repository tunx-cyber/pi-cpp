#pragma once

#include "pi/agent/types.h"
#include "pi/tools/workspace.h"

namespace pi
{

AgentTool make_read_tool(const ToolWorkspace& workspace);
AgentTool make_edit_tool(const ToolWorkspace& workspace);
AgentTool make_write_tool(const ToolWorkspace& workspace);
AgentTool make_grep_tool(const ToolWorkspace& workspace);
AgentTool make_find_tool(const ToolWorkspace& workspace);
AgentTool make_ls_tool(const ToolWorkspace& workspace);

}  // namespace pi
