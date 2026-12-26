#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include "pi/ai/json_util.h"
#include "pi/ai/openai_mini.h"
#include "pi/ai/transport_adapter.h"
#include "pi/net/http_client.h"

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

openai::ChatCompletionRequest build_chat_request(const ModelInfo& model,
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

}  // namespace

class OpenAiCompletionsTransport::Impl
{
   public:
    Impl(std::string baseUrl, std::string apiKey, std::chrono::milliseconds timeout)
        : baseUrl_(std::move(baseUrl)), apiKey_(std::move(apiKey)), timeout_(timeout)
    {
    }

    void stream_chat(const ModelInfo& model, const std::vector<Message>& messages,
                     const StreamRequestOptions& opts, const StreamEventSink& sink)
    {
        std::lock_guard<std::mutex> lock(stream_mutex_);
        const auto abort = opts.abort ? opts.abort : std::make_shared<std::atomic<bool>>(false);
        auto output = make_output(model);
        sink(StreamEvent{StreamEvent::Type::Start, -1, "", "", {}, StopReason::Stop, output});

        StreamEvent terminal;
        try
        {
            const auto& api_key = opts.apiKey && !opts.apiKey->empty() ? *opts.apiKey : apiKey_;
            if (api_key.empty())
            {
                throw std::runtime_error(
                    "Missing API key. Set PI_API_KEY (or OPENAI_API_KEY) before sending a prompt.");
            }

            openai::ClientOptions options;
            options.api_key = api_key;
            // 只有自定义模型使用自己的端点，内置模型始终跟随全局 baseUrl。
            const bool custom_endpoint = model.provider == "custom" && !model.baseUrl.empty();
            options.base_url = custom_endpoint ? model.baseUrl : baseUrl_;
            options.timeout = timeout_;
            openai::OpenAIClient client(std::move(options), net::make_http_client(abort));

            openai::RequestOptions request_options;
            request_options.max_retries = static_cast<size_t>(opts.maxRetries);
            request_options.timeout = opts.timeoutMs;
            request_options.headers = opts.headers;
            request_options.on_response = opts.onResponse;

            StreamContext ctx{output, sink, model, *abort};
            client.chat().completions().stream(
                build_chat_request(model, messages, opts), [this, &ctx](const SseEvent& sse)
                { return handle_sse_event(ctx, sse); }, request_options);

            for (size_t i = 0; i < output.content.size(); ++i)
            {
                finish_block(ctx, static_cast<int>(i));
            }
            if (abort->load() || output.stopReason == StopReason::Aborted)
                throw std::runtime_error("Request was aborted");
            if (output.stopReason == StopReason::Error)
                throw std::runtime_error(output.errorMessage.empty()
                                             ? "Provider returned an error stop reason"
                                             : output.errorMessage);
            if (!ctx.hasFinishReason)
            {
                throw std::runtime_error(
                    "Stream ended without finish_reason" +
                    (ctx.malformedChunks > 0
                         ? " (" + std::to_string(ctx.malformedChunks) + " malformed chunk(s))"
                         : ""));
            }
            terminal.type = StreamEvent::Type::Done;
        }
        catch (const std::exception& e)
        {
            output.stopReason = abort->load() ? StopReason::Aborted : StopReason::Error;
            output.errorMessage = e.what();
            terminal.type = StreamEvent::Type::Error;
        }
        terminal.reason = output.stopReason;
        terminal.message = std::move(output);
        sink(terminal);
    }

   private:
    struct StreamContext
    {
        StreamContext(Message& message, const StreamEventSink& event_sink,
                      const ModelInfo& model_info, const std::atomic<bool>& abort_flag)
            : output(message), sink(event_sink), model(model_info), abort(abort_flag)
        {
        }

        Message& output;
        const StreamEventSink& sink;
        const ModelInfo& model;
        const std::atomic<bool>& abort;
        bool hasFinishReason = false;
        int malformedChunks = 0;  // 无法解析的 SSE chunk 数（计入最终错误便于排查）
        int textBlockIndex = -1;
        int thinkingBlockIndex = -1;
        std::vector<std::string> partialArgs;
        std::vector<int> streamIndexes;
        std::map<int, int> byStreamIndex;
        std::map<std::string, int> byCallId;
    };

    Message make_output(const ModelInfo& model)
    {
        Message out;
        out.role = Role::Assistant;
        out.api = model.api;
        out.provider = model.provider;
        out.model = model.id;
        return out;
    }

    static void emit_block_start(StreamContext& ctx, StreamEvent::Type type, int index)
    {
        StreamEvent event;
        event.type = type;
        event.contentIndex = index;
        event.message = ctx.output;
        ctx.sink(event);
    }

    bool handle_sse_event(StreamContext& ctx, const SseEvent& sse)
    {
        if (ctx.abort.load()) return false;

        // 正常的流结束标记：不是 JSON，也不应计入 malformed chunk。
        if (sse.data == "[DONE]")
        {
            ctx.hasFinishReason = true;
            return false;
        }

        Json chunk;
        try
        {
            chunk = Json::parse(sse.data);
        }
        catch (...)
        {
            ++ctx.malformedChunks;
            return !ctx.abort.load();
        }
        if (!chunk.is_object())
        {
            ++ctx.malformedChunks;
            return !ctx.abort.load();
        }

        // 部分网关/代理在 200 流内用 {"error":{...}} 报错：必须显式转成错误，
        // 否则会被当成"没有 choices 的 chunk"吞掉，最终报成 finish_reason 缺失。
        if (chunk.contains("error"))
        {
            const auto message = openai::extract_error_message(chunk);
            ctx.output.stopReason = StopReason::Error;
            ctx.output.errorMessage =
                message.empty() ? "Provider returned an error chunk" : message;
            return false;
        }

        auto& output = ctx.output;

        // responseId / responseModel
        if (output.responseId.empty() && chunk.contains("id") && chunk["id"].is_string())
        {
            output.responseId = chunk["id"].get<std::string>();
        }
        if (chunk.contains("model") && chunk["model"].is_string())
        {
            const std::string model_id = chunk["model"].get<std::string>();
            if (!model_id.empty() && model_id != ctx.model.id && output.responseModel.empty())
            {
                output.responseModel = model_id;
            }
        }

        if (chunk.contains("usage") && chunk["usage"].is_object())
        {
            output.usage = parse_chunk_usage(chunk["usage"]);
        }

        Json choice;
        bool has_choice = false;
        if (chunk.contains("choices") && chunk["choices"].is_array() && !chunk["choices"].empty())
        {
            choice = chunk["choices"][0];
            has_choice = choice.is_object();
        }
        if (has_choice)
        {
            if (!chunk.contains("usage") && choice.contains("usage") && choice["usage"].is_object())
            {
                output.usage = parse_chunk_usage(choice["usage"]);
            }

            if (choice.contains("finish_reason") && choice["finish_reason"].is_string())
            {
                const auto mapping = map_stop_reason(choice["finish_reason"].get<std::string>());
                output.stopReason = mapping.reason;
                if (!mapping.errorMessage.empty()) output.errorMessage = mapping.errorMessage;
                ctx.hasFinishReason = true;
            }

            if (choice.contains("delta") && choice["delta"].is_object())
            {
                const Json& delta = choice["delta"];

                if (delta.contains("content") && delta["content"].is_string() &&
                    !delta["content"].get<std::string>().empty())
                {
                    const std::string text = delta["content"].get<std::string>();
                    ensure_text_block(ctx);
                    output.content[ctx.textBlockIndex].text += text;
                    StreamEvent event;
                    event.type = StreamEvent::Type::TextDelta;
                    event.contentIndex = ctx.textBlockIndex;
                    event.delta = text;
                    // 不随每个 delta 复制整条部分消息（O(n²)）：只有块边界/Done 事件携带 message。
                    ctx.sink(event);
                }

                // reasoning_content / reasoning / reasoning_text
                static const char* kReasoningFields[] = {"reasoning_content", "reasoning",
                                                         "reasoning_text"};
                std::string found_reasoning;
                for (const char* field : kReasoningFields)
                {
                    if (delta.contains(field) && delta[field].is_string() &&
                        !delta[field].get<std::string>().empty())
                    {
                        found_reasoning = field;
                        break;
                    }
                }
                if (!found_reasoning.empty())
                {
                    const std::string text = delta[found_reasoning].get<std::string>();
                    ensure_thinking_block(ctx, found_reasoning);
                    output.content[ctx.thinkingBlockIndex].thinking += text;
                    StreamEvent event;
                    event.type = StreamEvent::Type::ThinkingDelta;
                    event.contentIndex = ctx.thinkingBlockIndex;
                    event.delta = text;
                    ctx.sink(event);
                }

                if (delta.contains("tool_calls") && delta["tool_calls"].is_array())
                {
                    for (const auto& toolCall : delta["tool_calls"])
                    {
                        if (!toolCall.is_object()) continue;
                        const int block_index = ensure_tool_call_block(ctx, toolCall);
                        std::string delta_text;
                        if (toolCall.contains("function") && toolCall["function"].is_object() &&
                            toolCall["function"].contains("arguments") &&
                            toolCall["function"]["arguments"].is_string())
                        {
                            delta_text = toolCall["function"]["arguments"].get<std::string>();
                            // 只累积参数；解析放在 finish_block 一次完成（每个 delta 解析是
                            // O(n²)）。
                            ctx.partialArgs[block_index] += delta_text;
                        }
                        StreamEvent event;
                        event.type = StreamEvent::Type::ToolCallDelta;
                        event.contentIndex = block_index;
                        event.delta = delta_text;
                        ctx.sink(event);
                    }
                }

                // reasoning_details → thoughtSignature
                if (delta.contains("reasoning_details") && delta["reasoning_details"].is_array())
                {
                    for (const auto& detail : delta["reasoning_details"])
                    {
                        if (!detail.is_object()) continue;
                        if (detail.value("type", "") == "reasoning.encrypted" &&
                            detail.contains("id") && detail.contains("data"))
                        {
                            const std::string id = detail["id"].get<std::string>();
                            for (auto& block : output.content)
                            {
                                if (block.type == BlockType::ToolCall && block.id == id)
                                {
                                    block.thoughtSignature = detail.dump();
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
        return !ctx.abort.load();
    }

    void ensure_text_block(StreamContext& ctx)
    {
        auto& output = ctx.output;
        if (ctx.textBlockIndex >= 0) return;
        ContentBlock block;
        block.type = BlockType::Text;
        output.content.push_back(std::move(block));
        ctx.textBlockIndex = static_cast<int>(output.content.size()) - 1;
        ctx.partialArgs.emplace_back();
        ctx.streamIndexes.push_back(-1);
        emit_block_start(ctx, StreamEvent::Type::TextStart, ctx.textBlockIndex);
    }

    void ensure_thinking_block(StreamContext& ctx, const std::string& signature)
    {
        auto& output = ctx.output;
        if (ctx.thinkingBlockIndex >= 0) return;
        ContentBlock block;
        block.type = BlockType::Thinking;
        block.thinkingSignature = signature;
        output.content.push_back(std::move(block));
        ctx.thinkingBlockIndex = static_cast<int>(output.content.size()) - 1;
        ctx.partialArgs.emplace_back();
        ctx.streamIndexes.push_back(-1);
        emit_block_start(ctx, StreamEvent::Type::ThinkingStart, ctx.thinkingBlockIndex);
    }

    int ensure_tool_call_block(StreamContext& ctx, const Json& toolCall)
    {
        auto& output = ctx.output;
        const int stream_index = toolCall.contains("index") && toolCall["index"].is_number()
                                     ? toolCall["index"].get<int>()
                                     : -1;
        std::string id;
        if (toolCall.contains("id") && toolCall["id"].is_string())
            id = toolCall["id"].get<std::string>();

        int block_index = -1;
        if (stream_index >= 0)
        {
            const auto it = ctx.byStreamIndex.find(stream_index);
            if (it != ctx.byStreamIndex.end()) block_index = it->second;
        }
        if (block_index < 0 && !id.empty())
        {
            const auto it = ctx.byCallId.find(id);
            if (it != ctx.byCallId.end()) block_index = it->second;
        }
        if (block_index < 0)
        {
            ContentBlock block;
            block.type = BlockType::ToolCall;
            block.id = id;
            if (toolCall.contains("function") && toolCall["function"].is_object() &&
                toolCall["function"].contains("name") && toolCall["function"]["name"].is_string())
            {
                block.name = toolCall["function"]["name"].get<std::string>();
            }
            output.content.push_back(std::move(block));
            block_index = static_cast<int>(output.content.size()) - 1;
            ctx.partialArgs.emplace_back();
            ctx.streamIndexes.push_back(stream_index);
            if (stream_index >= 0) ctx.byStreamIndex[stream_index] = block_index;
            if (!id.empty()) ctx.byCallId[id] = block_index;
            emit_block_start(ctx, StreamEvent::Type::ToolCallStart, block_index);
        }
        if (stream_index >= 0 && ctx.streamIndexes[block_index] < 0)
        {
            ctx.streamIndexes[block_index] = stream_index;
            ctx.byStreamIndex[stream_index] = block_index;
        }
        if (!id.empty()) ctx.byCallId[id] = block_index;

        auto& block = output.content[block_index];
        if (block.id.empty() && !id.empty()) block.id = id;
        if (block.name.empty() && toolCall.contains("function") &&
            toolCall["function"].is_object() && toolCall["function"].contains("name") &&
            toolCall["function"]["name"].is_string())
        {
            block.name = toolCall["function"]["name"].get<std::string>();
        }
        return block_index;
    }

    void finish_block(StreamContext& ctx, int index)
    {
        auto& block = ctx.output.content[index];
        StreamEvent event;
        event.contentIndex = index;
        event.message = ctx.output;
        switch (block.type)
        {
            case BlockType::Text:
                event.type = StreamEvent::Type::TextEnd;
                event.content = block.text;
                break;
            case BlockType::Thinking:
                event.type = StreamEvent::Type::ThinkingEnd;
                event.content = block.thinking;
                break;
            case BlockType::ToolCall:
                block.arguments = parse_streaming_json(ctx.partialArgs[index]);
                event.type = StreamEvent::Type::ToolCallEnd;
                event.toolCall = block;
                break;
            default:
                return;
        }
        ctx.sink(event);
    }

    static Usage parse_chunk_usage(const Json& raw)
    {
        Usage usage;
        int64_t prompt = raw.value("prompt_tokens", 0);
        int64_t completion = raw.value("completion_tokens", 0);
        int64_t cache_read = 0;
        int64_t cache_write = 0;
        if (raw.contains("prompt_tokens_details") && raw["prompt_tokens_details"].is_object())
        {
            const auto& d = raw["prompt_tokens_details"];
            cache_read = d.value("cached_tokens", 0);
            cache_write = d.value("cache_write_tokens", 0);
        }
        else
        {
            cache_read = raw.value("prompt_cache_hit_tokens", 0);
        }
        usage.input = std::max<int64_t>(0, prompt - cache_read - cache_write);
        usage.output = completion;
        usage.cacheRead = cache_read;
        usage.cacheWrite = cache_write;
        usage.totalTokens = usage.input + usage.output + usage.cacheRead + usage.cacheWrite;
        return usage;
    }

    struct StopMapping
    {
        StopReason reason;
        std::string errorMessage;
    };

    static StopMapping map_stop_reason(const std::string& reason)
    {
        if (reason == "stop" || reason == "end") return {StopReason::Stop, ""};
        if (reason == "length") return {StopReason::Length, ""};
        if (reason == "function_call" || reason == "tool_calls") return {StopReason::ToolUse, ""};
        return {StopReason::Error, "Provider finish_reason: " + reason};
    }

    std::string baseUrl_;
    std::string apiKey_;
    std::chrono::milliseconds timeout_;
    std::mutex stream_mutex_;
};

OpenAiCompletionsTransport::OpenAiCompletionsTransport(std::string baseUrl, std::string apiKey,
                                                       std::chrono::milliseconds timeout)
    : impl_(std::make_unique<Impl>(std::move(baseUrl), std::move(apiKey), timeout))
{
}

OpenAiCompletionsTransport::~OpenAiCompletionsTransport() = default;

void OpenAiCompletionsTransport::stream_chat(const ModelInfo& model,
                                             const std::vector<Message>& messages,
                                             const StreamRequestOptions& opts,
                                             const StreamEventSink& sink)
{
    impl_->stream_chat(model, messages, opts, sink);
}

std::shared_ptr<TransportAdapter> make_openai_completions_transport(
    std::string baseUrl, std::string apiKey, std::chrono::milliseconds timeout)
{
    return std::make_shared<OpenAiCompletionsTransport>(std::move(baseUrl), std::move(apiKey),
                                                        timeout);
}

}  // namespace pi
