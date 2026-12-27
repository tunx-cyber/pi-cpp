#pragma once

#include <iosfwd>
#include <string>
#include <vector>

#include "pi/agent/types.h"
#include "pi/app/theme.h"

namespace pi
{

/**
 * 逐条回放会话消息（/resume 与 --resume 启动时使用）。
 * 只做展示：用户/助手文本、工具调用、工具结果；单条超长内容会截断。
 */
void write_conversation(std::ostream& out, const std::vector<AgentMessage>& messages,
                        const Theme& theme);

/** 需要完整回放字符串的调用方可使用此接口。 */
std::string format_conversation(const std::vector<AgentMessage>& messages, const Theme& theme);

/** 回放时单条正文的字节上限（超出追加 "...(truncated)"）。 */
inline constexpr size_t kConversationMaxChars = 2000;

}  // namespace pi
