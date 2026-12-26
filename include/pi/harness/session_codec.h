#pragma once

#include "pi/harness/session_types.h"

namespace pi
{

/** 消息 → wire JSON（pi 形状，存于 session 条目）。 */
Json message_to_session_json(const Message& message);
Message message_from_session_json(const Json& json);

/** 会话条目 ↔ wire JSON（镜像 pi 的 JSONL 格式）。解析失败抛 SessionError。 */
Json session_entry_to_json(const SessionTreeEntry& entry);
SessionTreeEntry session_entry_from_json(const Json& json, const std::string& filePath,
                                         int lineNumber);

}  // namespace pi
