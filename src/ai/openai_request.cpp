#include "pi/ai/openai_request.h"

#include <set>
#include <utility>

namespace pi
{
namespace
{

bool is_deepseek(const ModelInfo& model)
{
    return model.provider == "deepseek" || model.baseUrl.find("deepseek.com") != std::string::npos;
}

constexpr const char* kNonVisionUserImagePlaceholder =
    "(image omitted: model does not support images)";
constexpr const char* kNonVisionToolImagePlaceholder =
    "(tool image omitted: model does not support images)";

// 直接访问历史块，非视觉模型只生成占位文本，避免复制图片数据和整份消息历史。
template <typename Text, typename Image>
void visit_content(const Message& message, bool vision, Text text, Image image)
{
    const char* placeholder = message.role == Role::User ? kNonVisionUserImagePlaceholder
                                                         : kNonVisionToolImagePlaceholder;
    bool previous_placeholder = false;
    for (const auto& block : message.content)
    {
        if (block.type == BlockType::Image)
        {
            if (vision)
                image(block);
            else if (!previous_placeholder)
                text(placeholder);
            previous_placeholder = true;
            continue;
        }
        if (block.type == BlockType::Text) text(block.text);
        previous_placeholder = block.type == BlockType::Text && block.text == placeholder;
    }
}

openai::ChatMessageContent text_part(std::string text)
{
    return {openai::ChatMessageContent::Type::Text, std::move(text), {}};
}

openai::ChatMessageContent image_part(const ContentBlock& block)
{
    return {openai::ChatMessageContent::Type::Image,
            {},
            "data:" + block.mimeType + ";base64," + block.data};
}

openai::ChatMessage convert_assistant(const Message& msg, const ModelInfo& model,
                                      bool require_reasoning)
{
    openai::ChatMessage wire;
    wire.role = "assistant";
    const bool same_model =
        msg.provider == model.provider && msg.api == model.api && msg.model == model.id;
    std::string text;
    std::string thinking;
    std::string signature;
    for (const auto& block : msg.content)
    {
        if (block.type == BlockType::Text)
        {
            text += block.text;
        }
        else if (block.type == BlockType::Thinking)
        {
            if (block.thinking.find_first_not_of(" \t\n\r") == std::string::npos) continue;
            if (!same_model)
            {
                if (!block.redacted) text += block.thinking;
                continue;
            }
            if (signature.empty()) signature = block.thinkingSignature;
            if (!thinking.empty()) thinking += '\n';
            thinking += block.thinking;
        }
        else if (block.type == BlockType::ToolCall)
        {
            Json fn = {{"name", block.name}, {"arguments", block.arguments.dump()}};
            wire.tool_calls.push_back({block.id, "function", std::move(fn)});
        }
    }

    if (!text.empty()) wire.content.push_back(text_part(std::move(text)));
    // 沿用响应中的第一个非空字段名。DeepSeek 要求每条回放消息都有 reasoning_content。
    if (require_reasoning) wire.extra["reasoning_content"] = "";
    if (!signature.empty()) wire.extra[signature] = std::move(thinking);
    return wire;
}

// 每个工具结果单独发一条 tool 消息，整组图片必须在补齐缺失的结果之后发送。
std::vector<openai::ChatMessage> convert_messages(const std::vector<Message>& messages,
                                                  const ModelInfo& model,
                                                  const std::string& systemPrompt,
                                                  bool require_reasoning)
{
    std::vector<openai::ChatMessage> out;
    out.reserve(messages.size() + 1);
    if (!systemPrompt.empty())
    {
        auto& system = out.emplace_back();
        system.role = "system";
        system.content.push_back(text_part(systemPrompt));
    }

    const bool vision = model.supports_images();
    std::vector<std::string> pending_calls;
    std::set<std::string> result_ids;
    std::vector<openai::ChatMessageContent> attachments;
    const auto append_tool = [&](const std::string& id, std::string text)
    {
        auto& tool = out.emplace_back();
        tool.role = "tool";
        tool.tool_call_id = id;
        if (text.empty()) text = "(see attached image)";
        tool.content.push_back(text_part(std::move(text)));
    };
    const auto finish_tools = [&]
    {
        for (const auto& id : pending_calls)
            if (!result_ids.count(id)) append_tool(id, "No result provided");
        pending_calls.clear();
        result_ids.clear();
        if (!attachments.empty())
        {
            auto& user = out.emplace_back();
            user.role = "user";
            user.content.swap(attachments);
        }
    };

    for (const auto& msg : messages)
    {
        if (msg.role == Role::ToolResult)
        {
            std::string text;
            visit_content(
                msg, vision,
                [&](const std::string& value)
                {
                    if (!text.empty()) text += '\n';
                    text += value;
                },
                [&](const ContentBlock& block)
                {
                    if (attachments.empty())
                        attachments.push_back(text_part("Attached image(s) from tool result:"));
                    attachments.push_back(image_part(block));
                });
            result_ids.insert(msg.toolCallId);
            append_tool(msg.toolCallId, std::move(text));
            continue;
        }

        finish_tools();
        openai::ChatMessage wire;
        if (msg.role == Role::Assistant)
        {
            if (msg.stopReason == StopReason::Error || msg.stopReason == StopReason::Aborted)
                continue;
            wire = convert_assistant(msg, model, require_reasoning);
            for (const auto& call : wire.tool_calls) pending_calls.push_back(call.id);
        }
        else
        {
            wire.role = "user";
            visit_content(
                msg, vision,
                [&](const std::string& value) { wire.content.push_back(text_part(value)); },
                [&](const ContentBlock& block) { wire.content.push_back(image_part(block)); });
        }
        if (!wire.content.empty() || !wire.tool_calls.empty()) out.push_back(std::move(wire));
    }
    finish_tools();
    return out;
}

}  // namespace

openai::ChatCompletionRequest build_openai_chat_request(const ModelInfo& model,
                                                        const std::vector<Message>& messages,
                                                        const StreamRequestOptions& opts)
{
    const bool deepseek_reasoning = model.reasoning && is_deepseek(model);
    openai::ChatCompletionRequest request;
    request.model = model.id;
    request.messages = convert_messages(messages, model, opts.systemPrompt, deepseek_reasoning);
    request.max_tokens = opts.maxTokens;
    request.temperature = opts.temperature;
    request.stream_options = openai::ChatCompletionStreamOptions{true};
    if (deepseek_reasoning)
    {
        const bool enabled = opts.reasoning && *opts.reasoning != ThinkingLevel::Off;
        request.extra["thinking"] = {{"type", enabled ? "enabled" : "disabled"}};
    }
    if (model.reasoning && opts.reasoning)
    {
        const auto level = *opts.reasoning;
        const auto it = model.thinkingLevelMap.find(level);
        if (it != model.thinkingLevelMap.end() && it->second)
            request.reasoning_effort = *it->second;
        else if (level != ThinkingLevel::Off)
            request.reasoning_effort = to_string(level);
    }

    request.tools.reserve(opts.tools.size());
    for (const auto& tool : opts.tools)
    {
        openai::ChatToolFunctionDefinition fn{tool.name, tool.description, tool.parameters};
        request.tools.push_back({"function", std::move(fn)});
    }
    return request;
}

}  // namespace pi
