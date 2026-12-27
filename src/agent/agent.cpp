#include "pi/agent/agent.h"

#include <exception>
#include <stdexcept>

#include "pi/util/scope_exit.h"

namespace pi
{

Agent::Agent(AgentOptions options)
    : model_(options.model.value_or(ModelInfo{})),
      thinking_level_(options.thinkingLevel),
      tools_(std::move(options.tools)),
      messages_(std::make_shared<std::vector<AgentMessage>>(std::move(options.messages))),
      steering_queue_(),
      transport_(std::move(options.transport)),
      get_api_key_(std::move(options.getApiKey)),
      should_stop_after_turn_(std::move(options.shouldStopAfterTurn))
{
    if (options.systemPrompt) system_prompt_ = *options.systemPrompt;
}

std::function<void()> Agent::subscribe(AgentEventListener listener)
{
    auto alive = std::make_shared<std::atomic<bool>>(true);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        listeners_.push_back(
            [alive, listener = std::move(listener)](
                const AgentEvent& event, const std::shared_ptr<std::atomic<bool>>& signal)
            {
                if (alive->load()) listener(event, signal);
            });
    }
    return [alive] { alive->store(false); };
}

std::vector<AgentMessage> Agent::messages() const { return *message_snapshot(); }

MessageSnapshot Agent::message_snapshot() const
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    return messages_;
}

std::string Agent::system_prompt() const
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    return system_prompt_;
}

ModelInfo Agent::model() const
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    return model_;
}

ThinkingLevel Agent::thinking_level() const
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    return thinking_level_;
}

std::pair<ModelInfo, ThinkingLevel> Agent::model_settings() const
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    return {model_, thinking_level_};
}

void Agent::set_tools(std::vector<AgentTool> tools)
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    tools_ = std::move(tools);
}

void Agent::set_messages(std::vector<AgentMessage> messages)
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    messages_ = std::make_shared<std::vector<AgentMessage>>(std::move(messages));
}

void Agent::set_system_prompt(std::string prompt)
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    system_prompt_ = std::move(prompt);
}

void Agent::set_model(ModelInfo model)
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    model_ = std::move(model);
}

void Agent::set_thinking_level(ThinkingLevel level)
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    thinking_level_ = level;
}

void Agent::set_transport(std::shared_ptr<TransportAdapter> transport)
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    transport_ = std::move(transport);
}

void Agent::steer(AgentMessage message) { steering_queue_.enqueue(std::move(message)); }

void Agent::abort()
{
    std::shared_ptr<std::atomic<bool>> signal;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        signal = abort_;
    }
    if (signal) signal->store(true);
}

bool Agent::is_busy() const
{
    std::lock_guard<std::mutex> lock(busy_mutex_);
    return busy_;
}

void Agent::wait_for_idle()
{
    std::unique_lock<std::mutex> lock(busy_mutex_);
    idle_cv_.wait(lock, [this] { return !busy_; });
}

void Agent::reset()
{
    std::lock_guard<std::mutex> lock(state_mutex_);
    messages_ = std::make_shared<std::vector<AgentMessage>>();
    steering_queue_.clear();
}

void Agent::prompt(const std::string& text)
{
    std::vector<AgentMessage> messages;
    messages.push_back(Message::user(text));
    prompt_messages(messages);
}

void Agent::prompt_messages(const std::vector<AgentMessage>& messages)
{
    if (is_busy())
    {
        throw std::runtime_error(
            "Agent is already processing a prompt. Use steer() to queue a message, or wait for "
            "completion.");
    }
    std::vector<AgentMessage> prompts = messages;
    run_with_lifecycle(
        [this, prompts = std::move(prompts)](const std::shared_ptr<std::atomic<bool>>& signal)
        {
            AgentContext context;
            auto config = make_loop_config();
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                context.systemPrompt = system_prompt_;
                context.tools = tools_;
                // 停止钩子可以检查完整的可变上下文，其余请求直接借用已提交的历史。
                if (config.shouldStopAfterTurn)
                    context.messages = *messages_;
                else
                    config.getMessageSnapshot = [this] { return message_snapshot(); };
            }
            run_agent_loop(
                prompts, context, config, [this, &signal](const AgentEvent& event)
                { process_events(event, signal); }, signal);
        });
}

AgentLoopConfig Agent::make_loop_config()
{
    AgentLoopConfig config;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        config.model = model_;
        config.reasoning = thinking_level_ == ThinkingLevel::Off
                               ? std::optional<ThinkingLevel>(std::nullopt)
                               : std::optional<ThinkingLevel>(thinking_level_);
        config.transport = transport_;
        config.getApiKey = get_api_key_;
        config.shouldStopAfterTurn = should_stop_after_turn_;
    }
    config.getSteeringMessages = [this]() { return steering_queue_.drain(); };
    return config;
}

void Agent::run_with_lifecycle(
    const std::function<void(const std::shared_ptr<std::atomic<bool>>&)>& executor)
{
    {
        std::lock_guard<std::mutex> lock(busy_mutex_);
        if (busy_)
        {
            throw std::runtime_error("Agent is already processing.");
        }
        busy_ = true;
    }
    ScopeExit restore_idle(
        [this]() noexcept
        {
            {
                std::lock_guard<std::mutex> lock(busy_mutex_);
                busy_ = false;
            }
            idle_cv_.notify_all();
        });
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        abort_ = std::make_shared<std::atomic<bool>>(false);
    }

    try
    {
        executor(abort_);
    }
    catch (const std::exception& e)
    {
        handle_run_failure(e, abort_->load(), abort_);
    }
    catch (...)
    {
        handle_run_failure(std::runtime_error("unknown error"), abort_->load(), abort_);
    }
}

void Agent::handle_run_failure(const std::exception& error, bool aborted,
                               const std::shared_ptr<std::atomic<bool>>& signal)
{
    // model_ 可能被 UI 线程的 set_model 并发修改，先取快照
    ModelInfo model_snapshot;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        model_snapshot = model_;
    }

    Message failure;
    failure.role = Role::Assistant;
    ContentBlock block;
    block.type = BlockType::Text;
    failure.content.push_back(std::move(block));
    failure.api = model_snapshot.api;
    failure.provider = model_snapshot.provider;
    failure.model = model_snapshot.id;
    failure.stopReason = aborted ? StopReason::Aborted : StopReason::Error;
    failure.errorMessage = error.what();

    AgentEvent message_start;
    message_start.type = AgentEvent::Type::MessageStart;
    message_start.message = failure;
    process_events(message_start, signal);
    AgentEvent message_end;
    message_end.type = AgentEvent::Type::MessageEnd;
    message_end.message = failure;
    process_events(message_end, signal);
    AgentEvent turn_end;
    turn_end.type = AgentEvent::Type::TurnEnd;
    turn_end.message = failure;
    process_events(turn_end, signal);
    AgentEvent agent_end;
    agent_end.type = AgentEvent::Type::AgentEnd;
    process_events(agent_end, signal);
}

void Agent::process_events(const AgentEvent& event,
                           const std::shared_ptr<std::atomic<bool>>& signal)
{
    switch (event.type)
    {
        case AgentEvent::Type::MessageEnd:
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!messages_.unique())
                messages_ = std::make_shared<std::vector<AgentMessage>>(*messages_);
            messages_->push_back(event.message);
            break;
        }
        default:
            break;
    }

    // 监听器在 run 线程按订阅顺序同步调用
    std::vector<AgentEventListener> listeners;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        listeners = listeners_;
    }
    // Notify every subscriber even if one fails. The run boundary reports the first failure.
    std::exception_ptr listener_error;
    for (const auto& listener : listeners)
    {
        try
        {
            listener(event, signal);
        }
        catch (...)
        {
            if (!listener_error) listener_error = std::current_exception();
        }
    }
    if (listener_error) std::rethrow_exception(listener_error);
}

}  // namespace pi
