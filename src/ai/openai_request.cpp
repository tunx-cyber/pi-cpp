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

std::vector<ContentBlock> replace_images_with_placeholder(const std::vector<ContentBlock>& content,
                                                          const std::string& placeholder)
{
    std::vector<ContentBlock> result;
    bool previous_was_placeholder = false;
    for (const auto& block : content)
    {
        if (block.type == BlockType::Image)
        {
            if (!previous_was_placeholder)
            {
                ContentBlock text;
                text.type = BlockType::Text;
                text.text = placeholder;
                result.push_back(std::move(text));
            }
            previous_was_placeholder = true;
            continue;
        }
        result.push_back(block);
        previous_was_placeholder = (block.type == BlockType::Text && block.text == placeholder);
    }
    return result;
}

/**
 * 消息转换（镜像 pi 的 transformMessages）：非视觉模型图片降级、thinking 块跨模型处理、
 * 跳过 error/aborted 的 assistant 消息、为孤儿 tool call 补合成 toolResult。
 *
 * 单遍完成：每条消息只拷贝一次（旧实现第一遍转存、第二遍再拷一份）。
 */
std::vector<Message> transform_messages(const std::vector<Message>& messages,
                                        const ModelInfo& model)
{
    std::vector<Message> result;
    result.reserve(messages.size());

    // 待补 synthetic toolResult 的 tool call（指向 result 中已稳定存放的 ContentBlock）
    std::vector<const ContentBlock*> pending_tool_calls;
    std::set<std::string> existing_tool_result_ids;

    const auto insert_synthetic = [&]()
    {
        if (pending_tool_calls.empty()) return;
        for (const auto* tc : pending_tool_calls)
        {
            if (existing_tool_result_ids.count(tc->id) == 0)
            {
                result.push_back(Message::toolResult(tc->id, tc->name, "No result provided", true));
            }
        }
        pending_tool_calls.clear();
        existing_tool_result_ids.clear();
    };

    for (const auto& msg : messages)
    {
        if (msg.role == Role::Assistant)
        {
            insert_synthetic();
            if (msg.stopReason == StopReason::Error || msg.stopReason == StopReason::Aborted)
                continue;

            const bool same_model =
                msg.provider == model.provider && msg.api == model.api && msg.model == model.id;
            Message out = msg;
            out.content.clear();
            out.content.reserve(msg.content.size());
            for (const auto& block : msg.content)
            {
                if (block.type == BlockType::Thinking)
                {
                    if (block.redacted)
                    {
                        if (same_model) out.content.push_back(block);
                        continue;
                    }
                    if (same_model && !block.thinkingSignature.empty())
                    {
                        out.content.push_back(block);
                        continue;
                    }
                    if (block.thinking.find_first_not_of(" \t\n\r") == std::string::npos) continue;
                    if (same_model)
                    {
                        out.content.push_back(block);
                    }
                    else
                    {
                        ContentBlock text;
                        text.type = BlockType::Text;
                        text.text = block.thinking;
                        out.content.push_back(std::move(text));
                    }
                }
                else if (block.type == BlockType::ToolCall && !same_model)
                {
                    ContentBlock call = block;
                    if (!call.thoughtSignature.empty()) call.thoughtSignature.clear();
                    out.content.push_back(std::move(call));
                }
                else
                {
                    out.content.push_back(block);
                }
            }
            result.push_back(std::move(out));
            pending_tool_calls.clear();
            existing_tool_result_ids.clear();
            for (const auto& block : result.back().content)
            {
                if (block.type == BlockType::ToolCall) pending_tool_calls.push_back(&block);
            }
            continue;
        }

        if (msg.role == Role::User || msg.role == Role::ToolResult)
        {
            if (msg.role == Role::User) insert_synthetic();
            Message out = msg;
            if (!model.supports_images())
            {
                out.content = replace_images_with_placeholder(
                    msg.content, msg.role == Role::User ? kNonVisionUserImagePlaceholder
                                                        : kNonVisionToolImagePlaceholder);
            }
            if (msg.role == Role::ToolResult) existing_tool_result_ids.insert(msg.toolCallId);
            result.push_back(std::move(out));
            continue;
        }

        insert_synthetic();
        result.push_back(msg);
    }
    insert_synthetic();
    return result;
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

openai::ChatMessage convert_assistant(const Message& msg, bool require_reasoning)
{
    openai::ChatMessage wire;
    wire.role = "assistant";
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

/** 每个工具结果对应一条 tool 消息，整组图片放在所有结果之后的同一条 user 消息里。 */
void append_tool_results(std::vector<openai::ChatMessage>& out,
                         const std::vector<Message>& messages, size_t& next)
{
    openai::ChatMessage attachments;
    attachments.role = "user";
    while (next < messages.size() && messages[next].role == Role::ToolResult)
    {
        const auto& msg = messages[next++];
        std::string text;
        for (const auto& block : msg.content)
        {
            if (block.type == BlockType::Text)
            {
                if (!text.empty()) text += '\n';
                text += block.text;
            }
            else if (block.type == BlockType::Image)
            {
                if (attachments.content.empty())
                    attachments.content.push_back(text_part("Attached image(s) from tool result:"));
                attachments.content.push_back(image_part(block));
            }
        }

        auto& tool = out.emplace_back();
        tool.role = "tool";
        tool.tool_call_id = msg.toolCallId;
        if (text.empty()) text = "(see attached image)";
        tool.content.push_back(text_part(std::move(text)));
    }
    if (!attachments.content.empty()) out.push_back(std::move(attachments));
}

std::vector<openai::ChatMessage> convert_messages(const std::vector<Message>& messages,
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

    size_t next = 0;
    while (next < messages.size())
    {
        const auto& msg = messages[next];
        if (msg.role == Role::ToolResult)
        {
            append_tool_results(out, messages, next);
            continue;
        }
        ++next;

        openai::ChatMessage wire;
        if (msg.role == Role::Assistant)
        {
            wire = convert_assistant(msg, require_reasoning);
        }
        else
        {
            wire.role = "user";
            for (const auto& block : msg.content)
            {
                if (block.type == BlockType::Text) wire.content.push_back(text_part(block.text));
                if (block.type == BlockType::Image) wire.content.push_back(image_part(block));
            }
        }
        if (!wire.content.empty() || !wire.tool_calls.empty()) out.push_back(std::move(wire));
    }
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
    request.messages = convert_messages(transform_messages(messages, model), opts.systemPrompt,
                                        deepseek_reasoning);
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
