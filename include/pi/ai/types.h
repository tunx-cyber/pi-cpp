#pragma once

#include <cstdint>

#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pi
{

using Json = nlohmann::json;

enum class Role
{
    User,
    Assistant,
    ToolResult
};

enum class BlockType
{
    Text,
    Thinking,
    Image,
    ToolCall
};

enum class StopReason
{
    Stop,
    Length,
    ToolUse,
    Error,
    Aborted
};

enum class ThinkingLevel
{
    Off,
    Minimal,
    Low,
    Medium,
    High,
    Xhigh
};

enum class CacheRetention
{
    None,
    Short,
    Long
};

inline const char* to_string(ThinkingLevel level)
{
    switch (level)
    {
        case ThinkingLevel::Off:
            return "off";
        case ThinkingLevel::Minimal:
            return "minimal";
        case ThinkingLevel::Low:
            return "low";
        case ThinkingLevel::Medium:
            return "medium";
        case ThinkingLevel::High:
            return "high";
        case ThinkingLevel::Xhigh:
            return "xhigh";
    }
    return "off";
}

inline std::optional<ThinkingLevel> thinking_level_from_string(const std::string& s)
{
    if (s == "off") return ThinkingLevel::Off;
    if (s == "minimal") return ThinkingLevel::Minimal;
    if (s == "low") return ThinkingLevel::Low;
    if (s == "medium") return ThinkingLevel::Medium;
    if (s == "high") return ThinkingLevel::High;
    if (s == "xhigh") return ThinkingLevel::Xhigh;
    return std::nullopt;
}

inline const char* to_string(StopReason reason)
{
    switch (reason)
    {
        case StopReason::Stop:
            return "stop";
        case StopReason::Length:
            return "length";
        case StopReason::ToolUse:
            return "toolUse";
        case StopReason::Error:
            return "error";
        case StopReason::Aborted:
            return "aborted";
    }
    return "stop";
}

inline const char* to_string(Role role)
{
    switch (role)
    {
        case Role::User:
            return "user";
        case Role::Assistant:
            return "assistant";
        case Role::ToolResult:
            return "toolResult";
    }
    return "user";
}

/** Mirror of pi's Model interface, trimmed to openai-completions needs. */
struct ModelInfo
{
    std::string id;
    std::string name;
    std::string api;
    std::string provider;
    std::string baseUrl;
    bool reasoning = false;
    /** Provider-specific reasoning effort. Unmapped levels use their standard names. */
    std::map<ThinkingLevel, std::optional<std::string>> thinkingLevelMap;
    std::vector<std::string> input;  // "text" / "image"
    int64_t contextWindow = 0;
    int64_t maxTokens = 0;
    /** Optional custom headers for this model's provider. */
    std::map<std::string, std::string> headers;

    bool supports_images() const
    {
        for (const auto& i : input)
        {
            if (i == "image") return true;
        }
        return false;
    }
};

/** Content block mirroring pi's TextContent/ThinkingContent/ImageContent/ToolCall. */
struct ContentBlock
{
    BlockType type = BlockType::Text;

    // text / thinking
    std::string text;
    std::string thinking;
    std::string thinkingSignature;
    bool redacted = false;

    // image
    std::string data;  // base64
    std::string mimeType;

    // toolCall
    std::string id;
    std::string name;
    Json arguments = Json::object();
    std::string thoughtSignature;
};

/** Token usage mirroring pi's Usage（不含金额：单价随时变动，只记录 token 数量）。 */
struct Usage
{
    int64_t input = 0;
    int64_t output = 0;
    int64_t cacheRead = 0;
    int64_t cacheWrite = 0;
    int64_t totalTokens = 0;
};

/**
 * Unified message mirroring pi's UserMessage/AssistantMessage/ToolResultMessage.
 * User/toolResult content is stored as blocks (text/image); a plain string user
 * message is normalized to a single text block.
 */
struct Message
{
    Role role = Role::User;
    std::vector<ContentBlock> content;
    int64_t timestamp = 0;  // Unix ms

    // assistant fields
    std::string api;
    std::string provider;
    std::string model;
    std::string responseModel;
    std::string responseId;
    std::string errorMessage;
    Usage usage;
    StopReason stopReason = StopReason::Stop;

    // toolResult fields
    std::string toolCallId;
    std::string toolName;
    bool isError = false;
    Json details = Json::object();

    static Message user(std::string text, int64_t timestamp = 0)
    {
        Message m;
        m.role = Role::User;
        m.timestamp = timestamp;
        m.content.push_back(ContentBlock{});
        m.content.back().type = BlockType::Text;
        m.content.back().text = std::move(text);
        return m;
    }

    static Message toolResult(std::string callId, std::string name, std::string text, bool isError,
                              int64_t timestamp = 0)
    {
        Message m;
        m.role = Role::ToolResult;
        m.timestamp = timestamp;
        m.toolCallId = std::move(callId);
        m.toolName = std::move(name);
        m.isError = isError;
        m.content.push_back(ContentBlock{});
        m.content.back().type = BlockType::Text;
        m.content.back().text = std::move(text);
        return m;
    }

    /** Combined text of all text blocks. */
    std::string text_content() const
    {
        std::string out;
        for (const auto& block : content)
        {
            if (block.type == BlockType::Text)
            {
                out += block.text;
            }
        }
        return out;
    }

    bool has_tool_calls() const
    {
        for (const auto& block : content)
        {
            if (block.type == BlockType::ToolCall) return true;
        }
        return false;
    }
};

/**
 * stream_chat 的事件。块开始和结束时携带消息快照，Done/Error 携带最终消息。
 * Delta 只传新增内容，避免随每个 token 复制已累积的消息。
 */
struct StreamEvent
{
    enum class Type
    {
        Start,
        TextStart,
        TextDelta,
        TextEnd,
        ThinkingStart,
        ThinkingDelta,
        ThinkingEnd,
        ToolCallStart,
        ToolCallDelta,
        ToolCallEnd,
        Done,
        Error,
    };

    Type type = Type::Start;
    int contentIndex = -1;
    std::string delta;                     // text_delta / thinking_delta / toolcall_delta
    std::string content;                   // text_end / thinking_end full content
    ContentBlock toolCall;                 // toolcall_end
    StopReason reason = StopReason::Stop;  // done / error
    Message message;
};

/** Tool definition (JSON Schema parameters). */
struct Tool
{
    std::string name;
    std::string description;
    Json parameters = Json::object();
};

}  // namespace pi
