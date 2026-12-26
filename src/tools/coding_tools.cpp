#include "pi/tools/coding_tools.h"

#include "pi/tools/bash_tool.h"
#include "pi/tools/file_tools.h"
#include "pi/tools/web_tools.h"
#include "pi/tools/workspace.h"

namespace pi
{

std::vector<AgentTool> make_coding_tools(const std::string& cwd,
                                         const WebSearchConfig& searchConfig)
{
    const ToolWorkspace workspace(cwd);
    std::vector<AgentTool> tools;
    tools.reserve(9);
    tools.push_back(make_read_tool(workspace));
    tools.push_back(make_bash_tool(workspace));
    tools.push_back(make_edit_tool(workspace));
    tools.push_back(make_write_tool(workspace));
    tools.push_back(make_grep_tool(workspace));
    tools.push_back(make_find_tool(workspace));
    tools.push_back(make_ls_tool(workspace));
    tools.push_back(make_web_fetch_tool());
    tools.push_back(make_web_search_tool(searchConfig));
    return tools;
}

}  // namespace pi
