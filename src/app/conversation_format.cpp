#include "pi/app/conversation_format.h"

#include <sstream>
#include <utility>

namespace pi
{

namespace
{

std::string truncate_for_display(std::string text, size_t max_bytes)
{
    if (text.size() <= max_bytes) return text;
    while (max_bytes > 0 && (text[max_bytes] & 0xc0) == 0x80) --max_bytes;
    text.resize(max_bytes);
    text += "\n...(truncated)";
    return text;
}

std::string text_preview(const AgentMessage& message, size_t max_bytes)
{
    // 多取一个字节判断是否需要截断，避免先拼出整条长消息。
    std::string text;
    for (const auto& block : message.content)
    {
        if (block.type != BlockType::Text) continue;
        text.append(block.text, 0, max_bytes + 1 - text.size());
        if (text.size() > max_bytes) break;
    }
    return truncate_for_display(std::move(text), max_bytes);
}

}  // namespace

void write_conversation(std::ostream& out, const std::vector<AgentMessage>& messages,
                        const Theme& theme)
{
    if (messages.empty()) out << styled(theme, theme.dim, "(空会话)") << '\n';

    for (const auto& message : messages)
    {
        if (message.role == Role::User)
        {
            std::string text = text_preview(message, kConversationMaxChars);
            if (text.empty())
            {
                for (const auto& block : message.content)
                {
                    if (block.type == BlockType::Image)
                    {
                        text = "(图片)";
                        break;
                    }
                }
                if (text.empty()) continue;
            }
            out << styled(theme, theme.user, "[you]") << '\n' << text << "\n\n";
        }
        else if (message.role == Role::Assistant)
        {
            const std::string text = text_preview(message, kConversationMaxChars);
            if (!text.empty())
            {
                out << styled(theme, theme.assistant, "[assistant]") << '\n' << text << "\n\n";
            }
            for (const auto& block : message.content)
            {
                if (block.type != BlockType::ToolCall) continue;
                out << styled(theme, theme.tool,
                              "[tool] " + block.name + " " +
                                  truncate_for_display(block.arguments.dump(), 300))
                    << '\n';
            }
        }
        else if (message.role == Role::ToolResult)
        {
            const std::string text = text_preview(message, 500);
            if (text.empty()) continue;
            out << styled(theme, theme.dim, "[tool result] " + text) << '\n';
        }
    }
}

std::string format_conversation(const std::vector<AgentMessage>& messages, const Theme& theme)
{
    std::ostringstream out;
    write_conversation(out, messages, theme);
    return out.str();
}

}  // namespace pi
