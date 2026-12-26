#pragma once

#include "pi/agent/types.h"
#include "pi/tools/workspace.h"

namespace pi
{

AgentTool make_bash_tool(const ToolWorkspace& workspace);

}  // namespace pi
