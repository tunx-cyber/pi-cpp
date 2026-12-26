#include "pi/harness/session_codec.h"

#include <utility>

namespace pi
{

// ---------- 消息 ↔ wire JSON ----------

namespace
{

Json content_block_to_json(const ContentBlock& block)
{
    Json json = Json::object();
    switch (block.type)
    {
        case BlockType::Text:
            json["type"] = "text";
            json["text"] = block.text;
            break;
        case BlockType::Thinking:
            json["type"] = "thinking";
            json["thinking"] = block.thinking;
            if (!block.thinkingSignature.empty())
                json["thinkingSignature"] = block.thinkingSignature;
            if (block.redacted) json["redacted"] = true;
            break;
        case BlockType::Image:
            json["type"] = "image";
            json["data"] = block.data;
            json["mimeType"] = block.mimeType;
            break;
        case BlockType::ToolCall:
            json["type"] = "toolCall";
            json["id"] = block.id;
            json["name"] = block.name;
            json["arguments"] = block.arguments;
            if (!block.thoughtSignature.empty()) json["thoughtSignature"] = block.thoughtSignature;
            break;
    }
    return json;
}

ContentBlock content_block_from_json(const Json& json)
{
    ContentBlock block;
    const std::string type = json.value("type", "text");
    if (type == "text")
    {
        block.type = BlockType::Text;
        block.text = json.value("text", "");
    }
    else if (type == "thinking")
    {
        block.type = BlockType::Thinking;
        block.thinking = json.value("thinking", "");
        block.thinkingSignature = json.value("thinkingSignature", "");
        block.redacted = json.value("redacted", false);
    }
    else if (type == "image")
    {
        block.type = BlockType::Image;
        block.data = json.value("data", "");
        block.mimeType = json.value("mimeType", "");
    }
    else if (type == "toolCall")
    {
        block.type = BlockType::ToolCall;
        block.id = json.value("id", "");
        block.name = json.value("name", "");
        block.arguments = json.contains("arguments") ? json["arguments"] : Json::object();
        block.thoughtSignature = json.value("thoughtSignature", "");
    }
    return block;
}

}  // namespace

Json message_to_session_json(const Message& message)
{
    Json json = Json::object();
    json["role"] = to_string(message.role);
    Json content = Json::array();
    for (const auto& block : message.content) content.push_back(content_block_to_json(block));
    json["content"] = std::move(content);
    json["timestamp"] = message.timestamp;

    if (message.role == Role::Assistant)
    {
        if (!message.api.empty()) json["api"] = message.api;
        if (!message.provider.empty()) json["provider"] = message.provider;
        if (!message.model.empty()) json["model"] = message.model;
        if (!message.responseModel.empty()) json["responseModel"] = message.responseModel;
        if (!message.responseId.empty()) json["responseId"] = message.responseId;
        json["usage"] = Json{{"input", message.usage.input},
                             {"output", message.usage.output},
                             {"cacheRead", message.usage.cacheRead},
                             {"cacheWrite", message.usage.cacheWrite},
                             {"totalTokens", message.usage.totalTokens}};
        json["stopReason"] = to_string(message.stopReason);
        if (!message.errorMessage.empty()) json["errorMessage"] = message.errorMessage;
    }
    else if (message.role == Role::ToolResult)
    {
        json["toolCallId"] = message.toolCallId;
        json["toolName"] = message.toolName;
        json["isError"] = message.isError;
        if (message.details.is_object() && !message.details.empty())
            json["details"] = message.details;
    }
    return json;
}

Message message_from_session_json(const Json& json)
{
    Message message;
    const std::string role = json.value("role", "user");
    if (role == "assistant")
    {
        message.role = Role::Assistant;
    }
    else if (role == "toolResult")
    {
        message.role = Role::ToolResult;
    }
    else
    {
        message.role = Role::User;
    }
    if (json.contains("content") && json["content"].is_array())
    {
        for (const auto& block : json["content"])
            message.content.push_back(content_block_from_json(block));
    }
    message.timestamp = json.value("timestamp", 0LL);

    if (message.role == Role::Assistant)
    {
        message.api = json.value("api", "");
        message.provider = json.value("provider", "");
        message.model = json.value("model", "");
        message.responseModel = json.value("responseModel", "");
        message.responseId = json.value("responseId", "");
        if (json.contains("usage") && json["usage"].is_object())
        {
            const auto& usage = json["usage"];
            message.usage.input = usage.value("input", 0LL);
            message.usage.output = usage.value("output", 0LL);
            message.usage.cacheRead = usage.value("cacheRead", 0LL);
            message.usage.cacheWrite = usage.value("cacheWrite", 0LL);
            message.usage.totalTokens = usage.value("totalTokens", 0LL);
        }
        const std::string stop_reason = json.value("stopReason", "stop");
        message.stopReason = stop_reason == "stop"      ? StopReason::Stop
                             : stop_reason == "length"  ? StopReason::Length
                             : stop_reason == "toolUse" ? StopReason::ToolUse
                             : stop_reason == "error"   ? StopReason::Error
                                                        : StopReason::Aborted;
        message.errorMessage = json.value("errorMessage", "");
    }
    else if (message.role == Role::ToolResult)
    {
        message.toolCallId = json.value("toolCallId", "");
        message.toolName = json.value("toolName", "");
        message.isError = json.value("isError", false);
        if (json.contains("details")) message.details = json["details"];
    }
    return message;
}

// ---------- 条目 ↔ wire JSON ----------

Json session_entry_to_json(const SessionTreeEntry& entry)
{
    Json json = Json::object();
    json["id"] = entry.id;
    json["parentId"] = entry.parentId.empty() ? Json(nullptr) : Json(entry.parentId);
    json["timestamp"] = entry.timestamp;

    switch (entry.type)
    {
        case SessionTreeEntry::Type::Message:
            json["type"] = "message";
            json["message"] = message_to_session_json(entry.message);
            break;
        case SessionTreeEntry::Type::ThinkingLevelChange:
            json["type"] = "thinking_level_change";
            json["thinkingLevel"] = entry.thinkingLevel;
            break;
        case SessionTreeEntry::Type::ModelChange:
            json["type"] = "model_change";
            json["provider"] = entry.provider;
            json["modelId"] = entry.modelId;
            break;
        case SessionTreeEntry::Type::ActiveToolsChange:
            json["type"] = "active_tools_change";
            json["activeToolNames"] = entry.activeToolNames;
            break;
        case SessionTreeEntry::Type::Compaction:
            json["type"] = "compaction";
            json["summary"] = entry.summary;
            json["firstKeptEntryId"] = entry.firstKeptEntryId;
            json["tokensBefore"] = entry.tokensBefore;
            if (entry.details.is_object() && !entry.details.empty())
                json["details"] = entry.details;
            if (entry.fromHook) json["fromHook"] = true;
            break;
    }
    return json;
}

SessionTreeEntry session_entry_from_json(const Json& json, const std::string& filePath,
                                         int lineNumber)
{
    auto fail = [&](const std::string& message) -> SessionError
    {
        return session_error(SessionErrorCode::InvalidEntry,
                             "Invalid JSONL session file " + filePath + ": line " +
                                 std::to_string(lineNumber) + " " + message);
    };

    try
    {
        if (!json.is_object()) throw fail("is not a valid session entry");
        const std::string type = json.value("type", "");
        const std::string id = json.value("id", "");
        if (id.empty()) throw fail("is missing entry id");
        const std::string timestamp = json.value("timestamp", "");
        if (timestamp.empty()) throw fail("is missing timestamp");

        SessionTreeEntry entry;
        entry.id = id;
        entry.timestamp = timestamp;
        if (json.contains("parentId") && !json["parentId"].is_null())
        {
            if (!json["parentId"].is_string()) throw fail("has invalid parentId");
            entry.parentId = json["parentId"].get<std::string>();
        }

        if (type == "message")
        {
            entry.type = SessionTreeEntry::Type::Message;
            if (!json.contains("message")) throw fail("is missing message");
            entry.message = message_from_session_json(json["message"]);
        }
        else if (type == "thinking_level_change")
        {
            entry.type = SessionTreeEntry::Type::ThinkingLevelChange;
            entry.thinkingLevel = json.value("thinkingLevel", "");
        }
        else if (type == "model_change")
        {
            entry.type = SessionTreeEntry::Type::ModelChange;
            entry.provider = json.value("provider", "");
            entry.modelId = json.value("modelId", "");
        }
        else if (type == "active_tools_change")
        {
            entry.type = SessionTreeEntry::Type::ActiveToolsChange;
            if (json.contains("activeToolNames") && json["activeToolNames"].is_array())
            {
                for (const auto& name : json["activeToolNames"])
                    entry.activeToolNames.push_back(name.get<std::string>());
            }
        }
        else if (type == "compaction")
        {
            entry.type = SessionTreeEntry::Type::Compaction;
            entry.summary = json.value("summary", "");
            entry.firstKeptEntryId = json.value("firstKeptEntryId", "");
            entry.tokensBefore = json.value("tokensBefore", 0LL);
            if (json.contains("details")) entry.details = json["details"];
            entry.fromHook = json.value("fromHook", false);
        }
        else
        {
            throw fail("is missing entry type");
        }
        return entry;
    }
    catch (const Json::exception& error)
    {
        throw fail(error.what());
    }
}

}  // namespace pi
