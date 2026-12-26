#include "pi/agent/agent_loop.h"

#include <utility>

#include "pi/agent/tool_executor.h"

namespace pi
{
namespace
{

/** 流式 assistant 响应：LLM 调用 + 事件状态机，镜像 streamAssistantResponse。 */
Message stream_assistant_response(AgentContext& context, AgentLoopConfig& config,
                                  const std::shared_ptr<std::atomic<bool>>& signal,
                                  const AgentEventSink& emit)
{
    if (!config.transport)
    {
        // 防御：Agent 未配置 transport 时不再空指针解引用，而是以 error 事件终止本轮。
        Message failure;
        failure.role = Role::Assistant;
        failure.api = config.model.api;
        failure.provider = config.model.provider;
        failure.model = config.model.id;
        failure.stopReason = StopReason::Error;
        failure.errorMessage = "No transport configured";
        AgentEvent start;
        start.type = AgentEvent::Type::MessageStart;
        start.message = failure;
        emit(start);
        AgentEvent end;
        end.type = AgentEvent::Type::MessageEnd;
        end.message = failure;
        emit(end);
        return failure;
    }

    // Role 只有 user/assistant/toolResult 三种，无需再过滤拷贝：直接引用 context
    const std::vector<AgentMessage>& llm_messages = context.messages;

    std::optional<std::string> api_key;
    if (config.getApiKey)
    {
        try
        {
            api_key = config.getApiKey(config.model.provider);
        }
        catch (...)
        {
        }
    }

    StreamRequestOptions opts;
    opts.apiKey = api_key;
    opts.reasoning = config.reasoning;
    opts.systemPrompt = context.systemPrompt;
    std::vector<Tool> wire_tools;
    for (const auto& tool : context.tools)
    {
        Tool wire_tool;
        wire_tool.name = tool.name;
        wire_tool.description = tool.description;
        wire_tool.parameters = tool.parameters;
        wire_tools.push_back(std::move(wire_tool));
    }
    opts.tools = std::move(wire_tools);
    opts.abort = signal;

    Message final_message;
    bool added_partial = false;
    bool message_done = false;

    config.transport->stream_chat(
        config.model, llm_messages, opts,
        [&](const StreamEvent& event)
        {
            switch (event.type)
            {
                case StreamEvent::Type::Start:
                    final_message = event.message;
                    context.messages.push_back(final_message);
                    added_partial = true;
                    {
                        AgentEvent agent_event;
                        agent_event.type = AgentEvent::Type::MessageStart;
                        agent_event.message = final_message;
                        emit(agent_event);
                    }
                    break;

                case StreamEvent::Type::TextStart:
                case StreamEvent::Type::TextEnd:
                case StreamEvent::Type::ThinkingStart:
                case StreamEvent::Type::ThinkingEnd:
                case StreamEvent::Type::ToolCallStart:
                case StreamEvent::Type::ToolCallEnd:
                    // 块边界事件携带完整部分消息：同步到 transcript
                    if (added_partial)
                    {
                        final_message = event.message;
                        if (!context.messages.empty()) context.messages.back() = final_message;
                        AgentEvent agent_event;
                        agent_event.type = AgentEvent::Type::MessageUpdate;
                        agent_event.message = final_message;
                        agent_event.assistantMessageEvent = event;
                        emit(agent_event);
                    }
                    break;

                case StreamEvent::Type::TextDelta:
                case StreamEvent::Type::ThinkingDelta:
                case StreamEvent::Type::ToolCallDelta:
                    // delta 不带整条 message（否则每个 token 复制一次
                    // 已累积的回复，O(n²)）：只把增量透传给 UI。
                    if (added_partial)
                    {
                        AgentEvent agent_event;
                        agent_event.type = AgentEvent::Type::MessageUpdate;
                        agent_event.assistantMessageEvent = event;
                        emit(agent_event);
                    }
                    break;

                case StreamEvent::Type::Done:
                case StreamEvent::Type::Error:
                    final_message = event.message;
                    if (added_partial)
                    {
                        if (!context.messages.empty()) context.messages.back() = final_message;
                    }
                    else
                    {
                        context.messages.push_back(final_message);
                    }
                    if (!added_partial)
                    {
                        AgentEvent agent_event;
                        agent_event.type = AgentEvent::Type::MessageStart;
                        agent_event.message = final_message;
                        emit(agent_event);
                    }
                    {
                        AgentEvent agent_event;
                        agent_event.type = AgentEvent::Type::MessageEnd;
                        agent_event.message = final_message;
                        emit(agent_event);
                    }
                    message_done = true;
                    break;
            }
        });

    if (!message_done)
    {
        // 传输未发终止事件（不应发生；防御处理）
        if (added_partial)
        {
            if (!context.messages.empty()) context.messages.back() = final_message;
        }
        else
        {
            context.messages.push_back(final_message);
        }
        AgentEvent agent_event;
        agent_event.type = AgentEvent::Type::MessageEnd;
        agent_event.message = final_message;
        emit(agent_event);
    }
    return final_message;
}

void run_loop(AgentContext& current_context, std::vector<AgentMessage>& new_messages,
              AgentLoopConfig& config, const std::shared_ptr<std::atomic<bool>>& signal,
              const AgentEventSink& emit)
{
    bool first_turn = true;
    std::vector<AgentMessage> pending_messages;
    if (config.getSteeringMessages)
    {
        try
        {
            pending_messages = config.getSteeringMessages();
        }
        catch (...)
        {
        }
    }

    while (true)
    {
        bool has_more_tool_calls = true;

        while (has_more_tool_calls || !pending_messages.empty())
        {
            if (!first_turn)
            {
                AgentEvent turn_start;
                turn_start.type = AgentEvent::Type::TurnStart;
                emit(turn_start);
            }
            else
            {
                first_turn = false;
            }

            if (!pending_messages.empty())
            {
                for (const auto& message : pending_messages)
                {
                    AgentEvent start;
                    start.type = AgentEvent::Type::MessageStart;
                    start.message = message;
                    emit(start);
                    AgentEvent end;
                    end.type = AgentEvent::Type::MessageEnd;
                    end.message = message;
                    emit(end);
                    current_context.messages.push_back(message);
                    new_messages.push_back(message);
                }
                pending_messages.clear();
            }

            const Message message =
                stream_assistant_response(current_context, config, signal, emit);
            new_messages.push_back(message);

            if (message.stopReason == StopReason::Error ||
                message.stopReason == StopReason::Aborted)
            {
                AgentEvent turn_end;
                turn_end.type = AgentEvent::Type::TurnEnd;
                turn_end.message = message;
                emit(turn_end);
                AgentEvent agent_end;
                agent_end.type = AgentEvent::Type::AgentEnd;
                emit(agent_end);
                return;
            }

            std::vector<ContentBlock> tool_calls;
            for (const auto& block : message.content)
            {
                if (block.type == BlockType::ToolCall) tool_calls.push_back(block);
            }

            std::vector<Message> tool_results;
            has_more_tool_calls = false;
            if (!tool_calls.empty())
            {
                auto batch = execute_tool_calls(current_context.tools, tool_calls, emit, signal);
                tool_results = std::move(batch.messages);
                has_more_tool_calls = !batch.terminate;
                for (const auto& result : tool_results)
                {
                    current_context.messages.push_back(result);
                    new_messages.push_back(result);
                }
            }

            AgentEvent turn_end;
            turn_end.type = AgentEvent::Type::TurnEnd;
            turn_end.message = message;
            emit(turn_end);

            if (config.shouldStopAfterTurn)
            {
                ShouldStopAfterTurnContext stop_context;
                stop_context.message = &message;
                stop_context.toolResults = &tool_results;
                stop_context.context = &current_context;
                stop_context.newMessages = &new_messages;
                bool stop = false;
                try
                {
                    stop = config.shouldStopAfterTurn(stop_context);
                }
                catch (...)
                {
                }
                if (stop)
                {
                    AgentEvent agent_end;
                    agent_end.type = AgentEvent::Type::AgentEnd;
                    emit(agent_end);
                    return;
                }
            }

            pending_messages.clear();
            if (config.getSteeringMessages)
            {
                try
                {
                    pending_messages = config.getSteeringMessages();
                }
                catch (...)
                {
                }
            }
        }
        break;
    }

    AgentEvent agent_end;
    agent_end.type = AgentEvent::Type::AgentEnd;
    emit(agent_end);
}

}  // namespace

std::vector<AgentMessage> run_agent_loop(const std::vector<AgentMessage>& prompts,
                                         AgentContext& context, AgentLoopConfig& config,
                                         const AgentEventSink& emit,
                                         const std::shared_ptr<std::atomic<bool>>& signal)
{
    std::vector<AgentMessage> new_messages = prompts;
    for (const auto& prompt : prompts)
    {
        context.messages.push_back(prompt);
    }

    AgentEvent agent_start;
    agent_start.type = AgentEvent::Type::AgentStart;
    emit(agent_start);
    AgentEvent turn_start;
    turn_start.type = AgentEvent::Type::TurnStart;
    emit(turn_start);
    for (const auto& prompt : prompts)
    {
        AgentEvent start;
        start.type = AgentEvent::Type::MessageStart;
        start.message = prompt;
        emit(start);
        AgentEvent end;
        end.type = AgentEvent::Type::MessageEnd;
        end.message = prompt;
        emit(end);
    }

    run_loop(context, new_messages, config, signal, emit);
    return new_messages;
}

}  // namespace pi
