#include "pi/agent/tool_executor.h"

#include <cctype>

#include <algorithm>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "pi/agent/json_schema.h"
#include "pi/util/scope_exit.h"

namespace pi
{

namespace
{

bool tool_names_equal(const std::string& left, const std::string& right)
{
    if (left.size() != right.size()) return false;
    for (size_t i = 0; i < left.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(left[i])) !=
            std::tolower(static_cast<unsigned char>(right[i])))
            return false;
    }
    return true;
}

constexpr int kMaxConcurrentTools = 8;

struct PreparedToolCall
{
    const ContentBlock& call;
    const AgentTool* tool;
    std::optional<std::string> error;
};

struct ToolOutcome
{
    ToolResult result;
    bool isError = false;
};

ToolOutcome tool_error(const std::string& message)
{
    ToolResult result;
    result.content.emplace_back().text = message;
    return {std::move(result), true};
}

PreparedToolCall prepare_tool_call(const std::vector<AgentTool>& tools, const ContentBlock& call,
                                   const AgentEventSink& emit)
{
    AgentEvent start;
    start.type = AgentEvent::Type::ToolExecutionStart;
    start.toolCallId = call.id;
    start.toolName = call.name;
    start.args = call.arguments;
    emit(start);

    for (const auto& tool : tools)
    {
        if (!tool_names_equal(tool.name, call.name)) continue;
        try
        {
            return {call, &tool, validate_tool_args(tool, call.arguments)};
        }
        catch (const std::exception& error)
        {
            return {call, nullptr, error.what()};
        }
    }
    return {call, nullptr, "Tool " + call.name + " not found"};
}

ToolOutcome execute_prepared(const PreparedToolCall& prepared,
                             const std::shared_ptr<std::atomic<bool>>& signal)
{
    if (prepared.error) return tool_error(*prepared.error);
    if (signal && signal->load()) return tool_error("Operation aborted");
    try
    {
        const auto& call = prepared.call;
        return {prepared.tool->execute(call.id, call.arguments, signal), false};
    }
    catch (const std::exception& error)
    {
        return tool_error(error.what());
    }
    catch (...)
    {
        return tool_error("Unknown tool exception");
    }
}

void emit_tool_end(const ContentBlock& call, const ToolOutcome& outcome, const AgentEventSink& emit)
{
    AgentEvent end;
    end.type = AgentEvent::Type::ToolExecutionEnd;
    end.toolCallId = call.id;
    end.toolName = call.name;
    end.args = call.arguments;
    end.result = outcome.result;
    end.isError = outcome.isError;
    emit(end);
}

void append_tool_result(ExecutedToolBatch& batch, const ContentBlock& call, ToolOutcome&& outcome,
                        const AgentEventSink& emit)
{
    batch.terminate = (batch.messages.empty() || batch.terminate) && outcome.result.terminate;
    auto& message = batch.messages.emplace_back();
    message.role = Role::ToolResult;
    message.toolCallId = call.id;
    message.toolName = call.name;
    message.content = std::move(outcome.result.content);
    message.details = std::move(outcome.result.details);
    message.isError = outcome.isError;

    AgentEvent start;
    start.type = AgentEvent::Type::MessageStart;
    start.message = message;
    emit(start);
    AgentEvent end;
    end.type = AgentEvent::Type::MessageEnd;
    end.message = message;
    emit(end);
}

bool has_sequential_tool_call(const std::vector<ContentBlock>& tool_calls,
                              const std::vector<AgentTool>& tools)
{
    for (const auto& call : tool_calls)
    {
        for (const auto& tool : tools)
        {
            if (tool_names_equal(tool.name, call.name) &&
                tool.executionMode == ToolExecutionMode::Sequential)
                return true;
        }
    }
    return false;
}

ExecutedToolBatch execute_tool_calls_sequential(const std::vector<AgentTool>& tools,
                                                const std::vector<ContentBlock>& tool_calls,
                                                const AgentEventSink& emit,
                                                const std::shared_ptr<std::atomic<bool>>& signal)
{
    ExecutedToolBatch batch;
    batch.messages.reserve(tool_calls.size());
    for (const auto& call : tool_calls)
    {
        auto outcome = execute_prepared(prepare_tool_call(tools, call, emit), signal);
        emit_tool_end(call, outcome, emit);
        append_tool_result(batch, call, std::move(outcome), emit);
        if (signal && signal->load()) break;
    }
    return batch;
}

ExecutedToolBatch execute_tool_calls_parallel(const std::vector<AgentTool>& tools,
                                              const std::vector<ContentBlock>& tool_calls,
                                              const AgentEventSink& emit,
                                              const std::shared_ptr<std::atomic<bool>>& signal)
{
    std::vector<PreparedToolCall> entries;
    entries.reserve(tool_calls.size());
    for (const auto& call : tool_calls)
    {
        entries.push_back(prepare_tool_call(tools, call, emit));
        if (signal && signal->load()) break;
    }

    // 工作线程只执行工具，所有事件均由调用线程发出。
    std::vector<ToolOutcome> results(entries.size());
    std::vector<size_t> completion_order;
    completion_order.reserve(entries.size());
    std::mutex completion_mutex;
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::exception_ptr worker_error;

    auto worker = [&]
    {
        try
        {
            while (!failed.load())
            {
                const size_t i = next.fetch_add(1);
                if (i >= entries.size()) return;
                results[i] = execute_prepared(entries[i], signal);
                std::lock_guard<std::mutex> lock(completion_mutex);
                completion_order.push_back(i);
            }
        }
        catch (...)
        {
            std::lock_guard<std::mutex> lock(completion_mutex);
            if (!worker_error) worker_error = std::current_exception();
            failed.store(true);
        }
    };

    std::vector<std::thread> workers;
    const size_t worker_count = std::min(entries.size(), static_cast<size_t>(kMaxConcurrentTools));
    workers.reserve(worker_count);
    {
        ScopeExit join_workers(
            [&]() noexcept
            {
                for (auto& worker_thread : workers)
                    if (worker_thread.joinable()) worker_thread.join();
            });
        try
        {
            for (size_t i = 0; i < worker_count; ++i) workers.emplace_back(worker);
        }
        catch (...)
        {
            failed.store(true);
            throw;
        }
    }
    if (worker_error) std::rethrow_exception(worker_error);

    // 结束事件按完成顺序发送，模型收到的结果保持调用顺序。
    for (size_t index : completion_order) emit_tool_end(entries[index].call, results[index], emit);

    ExecutedToolBatch batch;
    batch.messages.reserve(results.size());
    for (size_t i = 0; i < results.size(); ++i)
        append_tool_result(batch, entries[i].call, std::move(results[i]), emit);
    return batch;
}

}  // namespace

ExecutedToolBatch execute_tool_calls(const std::vector<AgentTool>& tools,
                                     const std::vector<ContentBlock>& tool_calls,
                                     const AgentEventSink& emit,
                                     const std::shared_ptr<std::atomic<bool>>& signal)
{
    const bool sequential = has_sequential_tool_call(tool_calls, tools);
    if (sequential)
    {
        return execute_tool_calls_sequential(tools, tool_calls, emit, signal);
    }
    return execute_tool_calls_parallel(tools, tool_calls, emit, signal);
}

}  // namespace pi
