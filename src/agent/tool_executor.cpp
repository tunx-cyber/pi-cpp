#include "pi/agent/tool_executor.h"

#include <cctype>

#include <algorithm>
#include <exception>
#include <mutex>
#include <thread>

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
    const ContentBlock* toolCall = nullptr;
    const AgentTool* tool = nullptr;
    Json args;
};

struct FinalizedToolCallOutcome
{
    const ContentBlock* toolCall = nullptr;
    ToolResult result;
    bool isError = false;
};

ToolResult create_error_tool_result(const std::string& message)
{
    ToolResult result;
    ContentBlock block;
    block.type = BlockType::Text;
    block.text = message;
    result.content.push_back(std::move(block));
    return result;
}

bool should_terminate_tool_batch(const std::vector<FinalizedToolCallOutcome>& finalized)
{
    if (finalized.empty()) return false;
    for (const auto& outcome : finalized)
    {
        if (!outcome.result.terminate) return false;
    }
    return true;
}

Message create_tool_result_message(const FinalizedToolCallOutcome& finalized)
{
    Message message;
    message.role = Role::ToolResult;
    message.toolCallId = finalized.toolCall->id;
    message.toolName = finalized.toolCall->name;
    message.content = finalized.result.content;
    message.details = finalized.result.details;
    message.isError = finalized.isError;
    return message;
}

void emit_tool_result_message(const Message& message, const AgentEventSink& emit)
{
    AgentEvent start;
    start.type = AgentEvent::Type::MessageStart;
    start.message = message;
    emit(start);
    AgentEvent end;
    end.type = AgentEvent::Type::MessageEnd;
    end.message = message;
    emit(end);
}

/** 工具调用准备（preflight）：查工具 + schema 校验。失败返回 immediate outcome。 */
struct PreparationResult
{
    bool immediate = false;
    ToolResult result;
    bool isError = false;
    PreparedToolCall prepared;
};

PreparationResult prepare_tool_call(const std::vector<AgentTool>& tools,
                                    const ContentBlock& tool_call,
                                    const std::shared_ptr<std::atomic<bool>>& signal)
{
    const AgentTool* tool = nullptr;
    for (const auto& t : tools)
    {
        if (tool_names_equal(t.name, tool_call.name))
        {
            tool = &t;
            break;
        }
    }
    if (!tool)
    {
        return {true, create_error_tool_result("Tool " + tool_call.name + " not found"), true, {}};
    }

    try
    {
        PreparedToolCall prepared{&tool_call, tool, tool_call.arguments};
        const auto validation_error = validate_tool_args(*tool, prepared.args);
        if (validation_error)
        {
            return {true, create_error_tool_result(*validation_error), true, {}};
        }
        if (signal && signal->load())
        {
            return {true, create_error_tool_result("Operation aborted"), true, {}};
        }
        return {false, {}, false, std::move(prepared)};
    }
    catch (const std::exception& e)
    {
        return {true, create_error_tool_result(e.what()), true, {}};
    }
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
    std::vector<FinalizedToolCallOutcome> finalized_calls;
    std::vector<Message> messages;

    for (const auto& tool_call : tool_calls)
    {
        AgentEvent start;
        start.type = AgentEvent::Type::ToolExecutionStart;
        start.toolCallId = tool_call.id;
        start.toolName = tool_call.name;
        start.args = tool_call.arguments;
        emit(start);

        const auto preparation = prepare_tool_call(tools, tool_call, signal);
        FinalizedToolCallOutcome finalized;
        if (preparation.immediate)
        {
            finalized.toolCall = &tool_call;
            finalized.result = preparation.result;
            finalized.isError = preparation.isError;
        }
        else
        {
            FinalizedToolCallOutcome executed_outcome;
            executed_outcome.toolCall = &tool_call;
            try
            {
                executed_outcome.result = preparation.prepared.tool->execute(
                    tool_call.id, preparation.prepared.args, signal);
                executed_outcome.isError = false;
            }
            catch (const std::exception& e)
            {
                // 与并行路径保持一致：工具 execute 抛异常（如 LLM 传错参数类型触发
                // get<type>()）转为 error toolResult，而不是终结整轮对话。
                executed_outcome.result = create_error_tool_result(e.what());
                executed_outcome.isError = true;
            }
            finalized = executed_outcome;
        }

        AgentEvent end;
        end.type = AgentEvent::Type::ToolExecutionEnd;
        end.toolCallId = tool_call.id;
        end.toolName = tool_call.name;
        end.args = tool_call.arguments;
        end.result = finalized.result;
        end.isError = finalized.isError;
        emit(end);

        const auto tool_result_message = create_tool_result_message(finalized);
        emit_tool_result_message(tool_result_message, emit);
        finalized_calls.push_back(std::move(finalized));
        messages.push_back(std::move(tool_result_message));

        if (signal && signal->load()) break;
    }

    return {std::move(messages), should_terminate_tool_batch(finalized_calls)};
}

ExecutedToolBatch execute_tool_calls_parallel(const std::vector<AgentTool>& tools,
                                              const std::vector<ContentBlock>& tool_calls,
                                              const AgentEventSink& emit,
                                              const std::shared_ptr<std::atomic<bool>>& signal)
{
    struct Entry
    {
        bool immediate = false;
        FinalizedToolCallOutcome outcome;
        PreparedToolCall prepared;
    };

    std::vector<Entry> entries;
    for (const auto& tool_call : tool_calls)
    {
        AgentEvent start;
        start.type = AgentEvent::Type::ToolExecutionStart;
        start.toolCallId = tool_call.id;
        start.toolName = tool_call.name;
        start.args = tool_call.arguments;
        emit(start);

        auto preparation = prepare_tool_call(tools, tool_call, signal);
        Entry entry{};
        if (preparation.immediate)
        {
            entry.immediate = true;
            entry.outcome.toolCall = &tool_call;
            entry.outcome.result = preparation.result;
            entry.outcome.isError = preparation.isError;
        }
        else
        {
            entry.prepared = std::move(preparation.prepared);
        }
        entries.push_back(std::move(entry));
        if (signal && signal->load()) break;
    }

    // Workers execute tools only. Hooks and event dispatch stay on the run thread.
    std::vector<FinalizedToolCallOutcome> results(entries.size());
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
                auto& executed = results[i];
                if (entries[i].immediate)
                {
                    executed = entries[i].outcome;
                }
                else
                {
                    executed.toolCall = entries[i].prepared.toolCall;
                    try
                    {
                        if (signal && signal->load())
                        {
                            executed.result = create_error_tool_result("Operation aborted");
                            executed.isError = true;
                        }
                        else
                        {
                            executed.result = entries[i].prepared.tool->execute(
                                executed.toolCall->id, entries[i].prepared.args, signal);
                        }
                    }
                    catch (const std::exception& error)
                    {
                        executed.result = create_error_tool_result(error.what());
                        executed.isError = true;
                    }
                    catch (...)
                    {
                        executed.result = create_error_tool_result("Unknown tool exception");
                        executed.isError = true;
                    }
                }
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

    // R1 按完成序先发收集到的流式更新，再发 tool_execution_end
    for (size_t index : completion_order)
    {
        const auto& outcome = results[index];
        AgentEvent end;
        end.type = AgentEvent::Type::ToolExecutionEnd;
        end.toolCallId = outcome.toolCall->id;
        end.toolName = outcome.toolCall->name;
        end.args = outcome.toolCall->arguments;
        end.result = outcome.result;
        end.isError = outcome.isError;
        emit(end);
    }

    // toolResult 消息按 assistant 源序
    std::vector<Message> messages;
    for (auto& outcome : results)
    {
        const auto tool_result_message = create_tool_result_message(outcome);
        emit_tool_result_message(tool_result_message, emit);
        messages.push_back(std::move(tool_result_message));
    }

    return {std::move(messages), should_terminate_tool_batch(results)};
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
