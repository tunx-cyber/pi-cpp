#pragma once

#include <cstdint>

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pi/agent/types.h"

namespace pi
{

enum class SessionErrorCode
{
    NotFound,
    InvalidSession,
    InvalidEntry,
    InvalidForkTarget,
    Storage,
    Unknown
};

struct SessionError
{
    SessionErrorCode code = SessionErrorCode::Unknown;
    std::string message;
};

inline SessionError session_error(SessionErrorCode code, std::string message)
{
    return {code, std::move(message)};
}

struct SessionTreeEntry
{
    enum class Type
    {
        Message,
        ThinkingLevelChange,
        ModelChange,
        ActiveToolsChange,
        Compaction,
    };

    Type type = Type::Message;
    std::string id;
    std::string parentId;   // 空串 = null
    std::string timestamp;  // ISO 8601

    // message
    AgentMessage message;
    // thinking_level_change
    std::string thinkingLevel;
    // model_change
    std::string provider;
    std::string modelId;
    // active_tools_change
    std::vector<std::string> activeToolNames;
    // compaction
    std::string summary;
    std::string firstKeptEntryId;
    int64_t tokensBefore = 0;
    Json details = Json::object();
    bool fromHook = false;
};

struct SessionContext
{
    std::vector<AgentMessage> messages;
    std::string thinkingLevel = "off";
    std::optional<std::pair<std::string, std::string>> model;  // provider/modelId
    std::optional<std::vector<std::string>> activeToolNames;
};

struct SessionMetadata
{
    std::string id;
    std::string createdAt;
    std::string cwd;
    std::string path;
    std::string preview;   // 首个用户消息预览（/sessions 与 --resume 展示用）
    int messageCount = 0;  // 会话消息条数
};

}  // namespace pi
