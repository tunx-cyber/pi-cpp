#include "pi/harness/compaction.h"

#include <utility>

#include "pi/ai/json_util.h"

namespace pi
{

namespace
{

bool is_cut_point_entry(const SessionTreeEntry& entry)
{
    switch (entry.type)
    {
        case SessionTreeEntry::Type::Message:
        {
            const auto role = entry.message.role;
            return role == Role::User || role == Role::Assistant;
        }
        default:
            return false;
    }
}

int find_turn_start_index(const std::vector<SessionTreeEntry>& entries, int entryIndex,
                          int startIndex)
{
    for (int i = entryIndex; i >= startIndex; --i)
    {
        const auto& entry = entries[i];
        if (entry.type == SessionTreeEntry::Type::Message && entry.message.role == Role::User)
        {
            return i;
        }
    }
    return -1;
}

// 从最新消息向前累计。服务端用量已包含该轮之前的消息，遇到有效值即可停止。
bool include_in_estimate(ContextUsageEstimate& result, const AgentMessage& message, int index)
{
    if (message.role == Role::Assistant &&
        (message.stopReason == StopReason::Stop || message.stopReason == StopReason::Length ||
         message.stopReason == StopReason::ToolUse))
    {
        const auto tokens = calculate_context_tokens(message.usage);
        if (tokens > 0)
        {
            result.usageTokens = tokens;
            result.lastUsageIndex = index;
            result.tokens = tokens + result.trailingTokens;
            return true;
        }
    }
    result.trailingTokens += estimate_tokens(message);
    result.tokens = result.trailingTokens;
    return false;
}

}  // namespace

int64_t calculate_context_tokens(const Usage& usage)
{
    const int64_t sum = usage.input + usage.output + usage.cacheRead + usage.cacheWrite;
    return usage.totalTokens > 0 ? usage.totalTokens : sum;
}

int64_t estimate_tokens(const AgentMessage& message)
{
    int64_t bytes = 0;
    int64_t image_tokens = 0;
    for (const auto& block : message.content)
    {
        switch (block.type)
        {
            case BlockType::Text:
                bytes += static_cast<int64_t>(block.text.size());
                break;
            case BlockType::Image:
                image_tokens += kEstimatedImageTokens;
                break;
            case BlockType::Thinking:
                bytes += static_cast<int64_t>(block.thinking.size());
                break;
            case BlockType::ToolCall:
                bytes += static_cast<int64_t>(block.name.size()) +
                         static_cast<int64_t>(safe_json_stringify(block.arguments).size());
                break;
        }
    }
    return image_tokens + (bytes + kEstimatedBytesPerToken - 1) / kEstimatedBytesPerToken;
}

ContextUsageEstimate estimate_context_tokens(const std::vector<AgentMessage>& messages)
{
    ContextUsageEstimate result;
    for (int i = static_cast<int>(messages.size()) - 1; i >= 0; --i)
    {
        if (include_in_estimate(result, messages[i], i)) break;
    }
    return result;
}

CutPointResult find_cut_point(const std::vector<SessionTreeEntry>& entries, int startIndex,
                              int endIndex, int64_t keepRecentTokens)
{
    std::vector<int> cut_points;
    for (int i = startIndex; i < endIndex; ++i)
    {
        if (is_cut_point_entry(entries[i])) cut_points.push_back(i);
    }

    if (cut_points.empty())
    {
        return {startIndex, -1, false};
    }
    int64_t accumulated = 0;
    int cut_index = cut_points[0];

    for (int i = endIndex - 1; i >= startIndex; --i)
    {
        if (entries[i].type != SessionTreeEntry::Type::Message) continue;
        accumulated += estimate_tokens(entries[i].message);
        if (accumulated >= keepRecentTokens)
        {
            for (int c = 0; c < static_cast<int>(cut_points.size()); ++c)
            {
                if (cut_points[c] >= i)
                {
                    cut_index = cut_points[c];
                    break;
                }
            }
            break;
        }
    }
    while (cut_index > startIndex)
    {
        const auto& prev = entries[cut_index - 1];
        if (prev.type == SessionTreeEntry::Type::Compaction) break;
        if (prev.type == SessionTreeEntry::Type::Message) break;
        --cut_index;
    }

    const auto& cut_entry = entries[cut_index];
    const bool is_user_message =
        cut_entry.type == SessionTreeEntry::Type::Message && cut_entry.message.role == Role::User;
    const int turn_start_index =
        is_user_message ? -1 : find_turn_start_index(entries, cut_index, startIndex);

    CutPointResult result;
    result.firstKeptEntryIndex = cut_index;
    result.turnStartIndex = turn_start_index;
    result.isSplitTurn = !is_user_message && turn_start_index != -1;
    return result;
}

std::optional<AgentMessage> get_message_from_entry(const SessionTreeEntry& entry,
                                                   bool forCompaction)
{
    switch (entry.type)
    {
        case SessionTreeEntry::Type::Message:
            return entry.message;
        case SessionTreeEntry::Type::Compaction:
            if (forCompaction) return std::nullopt;
            {
                Message message;
                message.role = Role::User;
                message.content.push_back(ContentBlock{});
                message.content.back().type = BlockType::Text;
                message.content.back().text = std::string(kCompactionSummaryPrefix) +
                                              entry.summary + kCompactionSummarySuffix;
                return message;
            }
        default:
            return std::nullopt;
    }
}

Result<std::optional<CompactionPreparation>, CompactionError> prepare_compaction(
    const std::vector<SessionTreeEntry>& pathEntries, const CompactionSettings& settings)
{
    if (pathEntries.empty() || pathEntries.back().type == SessionTreeEntry::Type::Compaction)
    {
        return Result<std::optional<CompactionPreparation>, CompactionError>::ok_value(
            std::nullopt);
    }

    int prev_compaction_index = -1;
    for (int i = static_cast<int>(pathEntries.size()) - 1; i >= 0; --i)
    {
        if (pathEntries[i].type == SessionTreeEntry::Type::Compaction)
        {
            prev_compaction_index = i;
            break;
        }
    }

    std::string previous_summary;
    int boundary_start = 0;
    if (prev_compaction_index >= 0)
    {
        previous_summary = pathEntries[prev_compaction_index].summary;
        int first_kept_index = -1;
        for (int i = 0; i < static_cast<int>(pathEntries.size()); ++i)
        {
            if (pathEntries[i].id == pathEntries[prev_compaction_index].firstKeptEntryId)
            {
                first_kept_index = i;
                break;
            }
        }
        boundary_start = first_kept_index >= 0 ? first_kept_index : prev_compaction_index + 1;
    }
    const int boundary_end = static_cast<int>(pathEntries.size());

    // 与 build_context 一样只计最近一次摘要和保留的消息，无须复制整个分支。
    ContextUsageEstimate estimate;
    for (int i = boundary_end - 1; i >= boundary_start; --i)
    {
        const auto& entry = pathEntries[i];
        if (entry.type == SessionTreeEntry::Type::Message &&
            include_in_estimate(estimate, entry.message, i))
            break;
    }
    if (estimate.lastUsageIndex < 0 && prev_compaction_index >= 0)
    {
        const auto summary = get_message_from_entry(pathEntries[prev_compaction_index], false);
        estimate.tokens += estimate_tokens(*summary);
    }

    const auto cut_point =
        find_cut_point(pathEntries, boundary_start, boundary_end, settings.keepRecentTokens);
    const auto& first_kept_entry = pathEntries[cut_point.firstKeptEntryIndex];
    if (first_kept_entry.id.empty())
    {
        return Result<std::optional<CompactionPreparation>, CompactionError>::err_value(
            {CompactionErrorCode::InvalidSession,
             "First kept entry has no UUID - session may need migration"});
    }
    const std::string first_kept_entry_id = first_kept_entry.id;

    const int history_end =
        cut_point.isSplitTurn ? cut_point.turnStartIndex : cut_point.firstKeptEntryIndex;
    std::vector<AgentMessage> messages_to_summarize;
    for (int i = boundary_start; i < history_end; ++i)
    {
        if (pathEntries[i].type == SessionTreeEntry::Type::Message)
            messages_to_summarize.push_back(pathEntries[i].message);
    }
    std::vector<AgentMessage> turn_prefix_messages;
    if (cut_point.isSplitTurn)
    {
        for (int i = cut_point.turnStartIndex; i < cut_point.firstKeptEntryIndex; ++i)
        {
            if (pathEntries[i].type == SessionTreeEntry::Type::Message)
                turn_prefix_messages.push_back(pathEntries[i].message);
        }
    }

    // 没有可摘要的消息（例如新建会话只有 model_change/thinking_level_change 条目）：
    // 返回空 preparation，让调用方报 "Nothing to compact"，而不是对空对话发起 LLM 调用。
    if (messages_to_summarize.empty() && turn_prefix_messages.empty())
    {
        return Result<std::optional<CompactionPreparation>, CompactionError>::ok_value(
            std::nullopt);
    }

    FileOperations file_ops;
    if (prev_compaction_index >= 0)
    {
        const auto& prev = pathEntries[prev_compaction_index];
        if (!prev.fromHook && prev.details.is_object())
        {
            if (prev.details.contains("readFiles") && prev.details["readFiles"].is_array())
            {
                for (const auto& f : prev.details["readFiles"])
                    file_ops.read.insert(f.get<std::string>());
            }
            if (prev.details.contains("modifiedFiles") && prev.details["modifiedFiles"].is_array())
            {
                for (const auto& f : prev.details["modifiedFiles"])
                    file_ops.edited.insert(f.get<std::string>());
            }
        }
    }
    for (const auto& message : messages_to_summarize)
        extract_file_ops_from_message(message, file_ops);
    if (cut_point.isSplitTurn)
    {
        for (const auto& message : turn_prefix_messages)
            extract_file_ops_from_message(message, file_ops);
    }

    CompactionPreparation preparation;
    preparation.firstKeptEntryId = first_kept_entry_id;
    preparation.messagesToSummarize = std::move(messages_to_summarize);
    preparation.turnPrefixMessages = std::move(turn_prefix_messages);
    preparation.isSplitTurn = cut_point.isSplitTurn;
    preparation.tokensBefore = estimate.tokens;
    preparation.previousSummary = previous_summary;
    preparation.fileOps = std::move(file_ops);
    preparation.settings = settings;
    return Result<std::optional<CompactionPreparation>, CompactionError>::ok_value(
        std::move(preparation));
}

void extract_file_ops_from_message(const AgentMessage& message, FileOperations& fileOps)
{
    if (message.role != Role::Assistant) return;
    for (const auto& block : message.content)
    {
        if (block.type != BlockType::ToolCall) continue;
        if (!block.arguments.is_object()) continue;
        const auto path_it = block.arguments.find("path");
        if (path_it == block.arguments.end() || !path_it->is_string()) continue;
        const std::string path = path_it->get<std::string>();
        if (block.name == "read")
        {
            fileOps.read.insert(path);
        }
        else if (block.name == "write")
        {
            fileOps.written.insert(path);
        }
        else if (block.name == "edit")
        {
            fileOps.edited.insert(path);
        }
    }
}

}  // namespace pi
