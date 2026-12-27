#include "pi/harness/session.h"

#include <chrono>
#include <cstdio>
#include <ctime>

#include <algorithm>

#include "pi/harness/env.h"
#include "pi/harness/session_codec.h"
#include "pi/harness/uuid.h"

namespace pi
{

std::string iso_timestamp()
{
    const auto now = std::chrono::system_clock::now();
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const std::time_t seconds = ms / 1000;
    const int millis = static_cast<int>(ms % 1000);
    std::tm tm{};
    gmtime_r(&seconds, &tm);
    char buf[80];  // 容纳 snprintf 对各个 int 字段的最宽输出。
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, millis);
    return buf;
}

// ---------- JsonlSessionStorage ----------

namespace
{

std::string generate_entry_id(const std::map<std::string, size_t>& by_id)
{
    for (int i = 0; i < 100; ++i)
    {
        const std::string candidate = uuidv7().substr(0, 8);
        if (by_id.find(candidate) == by_id.end()) return candidate;
    }
    return uuidv7();
}

}  // namespace

JsonlSessionStorage::JsonlSessionStorage(JsonlSessionStorage&& other) noexcept
    : fs_(other.fs_),
      file_path_(std::move(other.file_path_)),
      metadata_(std::move(other.metadata_)),
      entries_(std::move(other.entries_)),
      by_id_(std::move(other.by_id_)),
      current_leaf_id_(std::move(other.current_leaf_id_))
{
    // mutex_ 不随对象移动：新对象持有一把全新的锁。
    // 移动只发生在存储被共享（shared_ptr）之前，因此不涉及并发持锁对象搬迁。
}

JsonlSessionStorage& JsonlSessionStorage::operator=(JsonlSessionStorage&& other) noexcept
{
    if (this != &other)
    {
        fs_ = other.fs_;
        file_path_ = std::move(other.file_path_);
        metadata_ = std::move(other.metadata_);
        entries_ = std::move(other.entries_);
        by_id_ = std::move(other.by_id_);
        current_leaf_id_ = std::move(other.current_leaf_id_);
    }
    return *this;
}

Result<JsonlSessionStorage, SessionError> JsonlSessionStorage::open(FileSystem& fs,
                                                                    const std::string& path)
{
    using OpenResult = Result<JsonlSessionStorage, SessionError>;
    JsonlSessionStorage storage;
    storage.fs_ = &fs;
    storage.file_path_ = path;
    storage.metadata_.path = path;
    size_t line_number = 0;
    bool header_seen = false;
    size_t broken_line = 0;
    std::optional<SessionError> error;
    const auto scanned = fs.for_each_line(
        path,
        [&](const std::string& line)
        {
            ++line_number;
            if (line.find_first_not_of(" \t\r\n") == std::string::npos) return true;
            if (broken_line)
            {
                // 损坏记录后又出现了非空行，不能当成写到一半的尾行。
                error = session_error(SessionErrorCode::InvalidEntry,
                                      "Invalid JSONL session file " + path + ": line " +
                                          std::to_string(broken_line) + " is not valid JSON");
                return false;
            }

            const auto json = Json::parse(line, nullptr, false);
            if (!header_seen)
            {
                if (!json.is_object() || !json.contains("type") || json["type"] != "session" ||
                    !json.contains("version") || json["version"] != 3)
                {
                    error = session_error(
                        SessionErrorCode::InvalidSession,
                        "Invalid JSONL session file " + path + ": unsupported session header");
                    return false;
                }
                try
                {
                    storage.metadata_.id = json.value("id", "");
                    storage.metadata_.createdAt = json.value("timestamp", "");
                    storage.metadata_.cwd = json.value("cwd", "");
                }
                catch (const Json::exception& e)
                {
                    error = session_error(SessionErrorCode::InvalidSession,
                                          "Invalid session header " + path + ": " + e.what());
                    return false;
                }
                header_seen = true;
                return true;
            }
            if (json.is_discarded())
            {
                broken_line = line_number;
                return true;
            }

            SessionTreeEntry entry;
            try
            {
                entry = session_entry_from_json(json, path, static_cast<int>(line_number));
            }
            catch (const SessionError& e)
            {
                error = e;
                return false;
            }
            if (!entry.parentId.empty() && !storage.by_id_.count(entry.parentId))
            {
                error = session_error(SessionErrorCode::InvalidEntry,
                                      "Invalid JSONL session file " + path + ": line " +
                                          std::to_string(line_number) +
                                          " references an unknown parent");
                return false;
            }
            if (!storage.by_id_.emplace(entry.id, storage.entries_.size()).second)
            {
                error = session_error(
                    SessionErrorCode::InvalidEntry,
                    "Invalid JSONL session file " + path + ": duplicate entry id " + entry.id);
                return false;
            }
            storage.entries_.push_back(std::move(entry));
            return true;
        });
    if (!scanned.ok)
        return OpenResult::err_value(
            session_error(SessionErrorCode::InvalidSession,
                          "Failed to read session " + path + ": " + scanned.error.message));
    if (error) return OpenResult::err_value(std::move(*error));
    if (!header_seen)
        return OpenResult::err_value(
            session_error(SessionErrorCode::InvalidSession,
                          "Invalid JSONL session file " + path + ": missing session header"));
    if (broken_line)
    {
        const auto repaired = fs.truncate_after_lines(path, broken_line - 1);
        if (!repaired.ok)
            return OpenResult::err_value(session_error(
                SessionErrorCode::Storage,
                "Failed to repair truncated session " + path + ": " + repaired.error.message));
    }
    if (!storage.entries_.empty()) storage.current_leaf_id_ = storage.entries_.back().id;
    return OpenResult::ok_value(std::move(storage));
}

Result<JsonlSessionStorage, SessionError> JsonlSessionStorage::create(FileSystem& fs,
                                                                      const std::string& path,
                                                                      const std::string& cwd,
                                                                      const std::string& sessionId)
{
    Json header = Json::object();
    header["type"] = "session";
    header["version"] = 3;
    header["id"] = sessionId;
    header["timestamp"] = iso_timestamp();
    header["cwd"] = cwd;

    const auto write = fs.write_file(path, header.dump() + "\n");
    if (!write.ok)
    {
        return Result<JsonlSessionStorage, SessionError>::err_value(
            session_error(SessionErrorCode::Storage,
                          "Failed to create session " + path + ": " + write.error.message));
    }

    JsonlSessionStorage storage;
    storage.fs_ = &fs;
    storage.file_path_ = path;
    storage.metadata_.id = sessionId;
    storage.metadata_.createdAt = header["timestamp"].get<std::string>();
    storage.metadata_.cwd = cwd;
    storage.metadata_.path = path;
    return Result<JsonlSessionStorage, SessionError>::ok_value(std::move(storage));
}

Result<std::string, SessionError> JsonlSessionStorage::get_leaf_id() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!current_leaf_id_.empty() && by_id_.find(current_leaf_id_) == by_id_.end())
    {
        return Result<std::string, SessionError>::err_value(session_error(
            SessionErrorCode::InvalidSession, "Entry " + current_leaf_id_ + " not found"));
    }
    return Result<std::string, SessionError>::ok_value(current_leaf_id_);
}

Result<std::string, SessionError> JsonlSessionStorage::append_child(SessionTreeEntry entry)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!fs_)
        return Result<std::string, SessionError>::err_value(
            session_error(SessionErrorCode::InvalidSession, "Session storage is not open"));
    entry.id = generate_entry_id(by_id_);
    entry.parentId = current_leaf_id_;
    entry.timestamp = iso_timestamp();
    const auto append = append_entry_locked(std::move(entry));
    if (!append.ok) return Result<std::string, SessionError>::err_value(append.error);
    return Result<std::string, SessionError>::ok_value(entries_.back().id);
}

Result<void, SessionError> JsonlSessionStorage::append_entry_locked(SessionTreeEntry entry)
{
    if (entry.id.empty() || by_id_.find(entry.id) != by_id_.end())
    {
        return Result<void, SessionError>::err_value(session_error(
            SessionErrorCode::InvalidEntry, "Session entry id is missing or duplicated"));
    }
    if (!entry.parentId.empty() && by_id_.find(entry.parentId) == by_id_.end())
    {
        return Result<void, SessionError>::err_value(session_error(
            SessionErrorCode::NotFound, "Parent entry " + entry.parentId + " not found"));
    }
    const auto append = fs_->append_file(file_path_, session_entry_to_json(entry).dump() + "\n");
    if (!append.ok)
    {
        return Result<void, SessionError>::err_value(session_error(
            SessionErrorCode::Storage, "Failed to append session entry: " + append.error.message));
    }
    by_id_[entry.id] = entries_.size();
    entries_.push_back(std::move(entry));
    current_leaf_id_ = entries_.back().id;
    return Result<void, SessionError>::ok_value();
}

Result<std::vector<SessionTreeEntry>, SessionError> JsonlSessionStorage::get_path_to_root(
    const std::string& leafId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto indices = path_indices_locked(leafId);
    if (!indices.ok)
        return Result<std::vector<SessionTreeEntry>, SessionError>::err_value(indices.error);
    std::vector<SessionTreeEntry> path;
    path.reserve(indices.value.size());
    for (size_t i : indices.value) path.push_back(entries_[i]);
    return Result<std::vector<SessionTreeEntry>, SessionError>::ok_value(std::move(path));
}

Result<std::vector<size_t>, SessionError> JsonlSessionStorage::path_indices_locked(
    const std::string& leafId) const
{
    using PathResult = Result<std::vector<size_t>, SessionError>;
    std::vector<size_t> path;
    const std::string* current = &leafId;
    while (!current->empty())
    {
        const auto it = by_id_.find(*current);
        if (it == by_id_.end())
            return PathResult::err_value(
                session_error(SessionErrorCode::NotFound, "Entry " + *current + " not found"));
        // 加载和追加均要求父节点先存在，沿父链回溯时下标必须严格递减。
        if (!path.empty() && it->second >= path.back())
            return PathResult::err_value(
                session_error(SessionErrorCode::InvalidSession,
                              "Session tree contains a parent cycle at entry " + *current));
        path.push_back(it->second);
        current = &entries_[it->second].parentId;
    }
    std::reverse(path.begin(), path.end());
    return PathResult::ok_value(std::move(path));
}

Result<std::vector<SessionTreeEntry>, SessionError> JsonlSessionStorage::get_entries() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return Result<std::vector<SessionTreeEntry>, SessionError>::ok_value(entries_);
}

// ---------- Session ----------

SessionMetadata Session::metadata() const
{
    return storage_ ? storage_->metadata() : SessionMetadata{};
}

Result<std::vector<SessionTreeEntry>, SessionError> Session::get_entries() const
{
    if (!storage_)
        return Result<std::vector<SessionTreeEntry>, SessionError>::err_value(
            session_error(SessionErrorCode::Unknown, "no storage"));
    return storage_->get_entries();
}

Result<std::vector<SessionTreeEntry>, SessionError> Session::get_branch(
    const std::string& fromId) const
{
    if (!storage_)
        return Result<std::vector<SessionTreeEntry>, SessionError>::err_value(
            session_error(SessionErrorCode::Unknown, "no storage"));
    if (!fromId.empty()) return storage_->get_path_to_root(fromId);
    const auto leaf = storage_->get_leaf_id();
    if (!leaf.ok) return Result<std::vector<SessionTreeEntry>, SessionError>::err_value(leaf.error);
    return storage_->get_path_to_root(leaf.value);
}

Result<SessionContext, SessionError> Session::build_context() const
{
    if (!storage_)
        return Result<SessionContext, SessionError>::err_value(
            session_error(SessionErrorCode::Unknown, "no storage"));
    return storage_->build_context();
}

Result<SessionContext, SessionError> JsonlSessionStorage::build_context() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto branch = path_indices_locked(current_leaf_id_);
    if (!branch.ok) return Result<SessionContext, SessionError>::err_value(branch.error);

    SessionContext context;
    const SessionTreeEntry* compaction = nullptr;

    for (size_t index : branch.value)
    {
        const auto& entry = entries_[index];
        switch (entry.type)
        {
            case SessionTreeEntry::Type::ThinkingLevelChange:
                context.thinkingLevel = entry.thinkingLevel;
                break;
            case SessionTreeEntry::Type::ModelChange:
                context.model = std::make_pair(entry.provider, entry.modelId);
                break;
            case SessionTreeEntry::Type::Message:
                if (entry.message.role == Role::Assistant)
                {
                    context.model = std::make_pair(entry.message.provider, entry.message.model);
                }
                break;
            case SessionTreeEntry::Type::ActiveToolsChange:
                context.activeToolNames = entry.activeToolNames;
                break;
            case SessionTreeEntry::Type::Compaction:
                compaction = &entry;
                break;
            default:
                break;
        }
    }
    auto first = branch.value.begin();
    if (compaction)
    {
        Message summary;
        summary.role = Role::User;
        summary.content.push_back(ContentBlock{});
        summary.content.back().type = BlockType::Text;
        summary.content.back().text =
            "The conversation history before this point was compacted into the following "
            "summary:\n\n<summary>\n" +
            compaction->summary + "\n</summary>";
        context.messages.push_back(std::move(summary));
        first = std::find_if(first, branch.value.end(), [&](size_t index)
                             { return entries_[index].id == compaction->firstKeptEntryId; });
    }
    context.messages.reserve(context.messages.size() + (branch.value.end() - first));
    for (auto it = first; it != branch.value.end(); ++it)
    {
        const auto& entry = entries_[*it];
        if (entry.type == SessionTreeEntry::Type::Message)
            context.messages.push_back(entry.message);
    }
    return Result<SessionContext, SessionError>::ok_value(std::move(context));
}

Result<std::string, SessionError> Session::append_typed_entry(SessionTreeEntry entry)
{
    if (!storage_)
        return Result<std::string, SessionError>::err_value(
            session_error(SessionErrorCode::Unknown, "no storage"));
    // append_child 在存储内部一次加锁完成 id 分配、parent 挂接与落盘，
    // 保证 UI 线程（切换命令）与 run 线程（消息持久化）并发追加时历史链保持线性。
    return storage_->append_child(std::move(entry));
}

Result<std::string, SessionError> Session::append_message(const AgentMessage& message)
{
    SessionTreeEntry entry;
    entry.type = SessionTreeEntry::Type::Message;
    entry.message = message;
    return append_typed_entry(std::move(entry));
}

Result<std::string, SessionError> Session::append_thinking_level_change(const std::string& level)
{
    SessionTreeEntry entry;
    entry.type = SessionTreeEntry::Type::ThinkingLevelChange;
    entry.thinkingLevel = level;
    return append_typed_entry(std::move(entry));
}

Result<std::string, SessionError> Session::append_model_change(const std::string& provider,
                                                               const std::string& modelId)
{
    SessionTreeEntry entry;
    entry.type = SessionTreeEntry::Type::ModelChange;
    entry.provider = provider;
    entry.modelId = modelId;
    return append_typed_entry(std::move(entry));
}

Result<std::string, SessionError> Session::append_active_tools_change(
    const std::vector<std::string>& names)
{
    SessionTreeEntry entry;
    entry.type = SessionTreeEntry::Type::ActiveToolsChange;
    entry.activeToolNames = names;
    return append_typed_entry(std::move(entry));
}

Result<std::string, SessionError> Session::append_compaction(const std::string& summary,
                                                             const std::string& firstKeptEntryId,
                                                             int64_t tokensBefore,
                                                             const Json& details, bool fromHook)
{
    SessionTreeEntry entry;
    entry.type = SessionTreeEntry::Type::Compaction;
    entry.summary = summary;
    entry.firstKeptEntryId = firstKeptEntryId;
    entry.tokensBefore = tokensBefore;
    entry.details = details;
    entry.fromHook = fromHook;
    return append_typed_entry(std::move(entry));
}

}  // namespace pi
