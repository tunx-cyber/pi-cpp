#include <unistd.h>

#include <cctype>
#include <cerrno>

#include <iostream>
#include <sstream>
#include <utility>

#include "pi/app/repl.h"
#include "pi/app/usage_format.h"

namespace pi
{
namespace
{

/** 错误信息里是否提到 thinking/reasoning（用于给出调整提示）。 */
bool mentions_thinking(const std::string& text)
{
    std::string lower;
    lower.reserve(text.size());
    for (char c : text) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower.find("thinking") != std::string::npos ||
           lower.find("reasoning") != std::string::npos;
}

/** 读取字符串参数；非 object 或类型不符时返回空串（nlohmann 的 value() 遇到类型不符会抛）。 */
std::string string_arg(const Json& args, const char* key)
{
    if (!args.is_object()) return "";
    const auto it = args.find(key);
    return it != args.end() && it->is_string() ? it->get<std::string>() : std::string();
}

/** 格式化 usage 为四项 token 单行文本（单价无法确定，不换算金额）。 */
std::string format_usage_line(const Usage& usage) { return "Tokens: " + format_token_usage(usage); }

}  // namespace

void Repl::handle_agent_event(const AgentEvent& event)
{
    if (event.type == AgentEvent::Type::MessageUpdate && event.assistantMessageEvent)
    {
        const auto& stream_event = *event.assistantMessageEvent;
        if (stream_event.type == StreamEvent::Type::TextDelta ||
            stream_event.type == StreamEvent::Type::ThinkingDelta)
        {
            enqueue(UiEvent{UiEvent::Type::Delta, stream_event.delta, "", ""});
        }
    }
    if (event.type == AgentEvent::Type::ToolExecutionStart)
    {
        // 提取工具特有信息用于展示
        std::string detail;
        if (event.toolName == "bash")
            detail = string_arg(event.args, "command");
        else if (event.toolName == "edit")
            detail = string_arg(event.args, "path");
        enqueue(UiEvent{UiEvent::Type::ToolStart, "", event.toolName, std::move(detail)});
    }
    if (event.type == AgentEvent::Type::ToolExecutionEnd)
    {
        // 收集工具输出的文本部分；edit 工具生成 diff 格式
        std::string detail;
        if (event.toolName == "edit" && !event.isError)
        {
            // LLM 可能传非字符串参数；参数类型不符时直接当作空串，避免抛异常中断整轮
            const std::string old_str = string_arg(event.args, "oldString");
            const std::string new_str = string_arg(event.args, "newString");
            // 格式：每行前加 -（删除）/ +（新增），左侧空白填充对齐
            auto format_diff = [](const std::string& s, const char* prefix)
            {
                std::string out;
                std::istringstream stream(s);
                std::string line;
                while (std::getline(stream, line)) out += std::string(prefix) + line + "\n";
                if (s.empty() || s.back() == '\n') out += std::string(prefix) + "\n";
                return out;
            };
            detail = format_diff(old_str, "- ") + format_diff(new_str, "+ ");
            // 去掉末尾多余换行
            while (!detail.empty() && detail.back() == '\n') detail.pop_back();
        }
        else if (event.toolName == "bash" || event.toolName == "edit")
        {
            for (const auto& block : event.result.content)
            {
                if (block.type == BlockType::Text) detail += block.text;
            }
        }
        UiEvent ui_event{UiEvent::Type::ToolEnd, "", event.toolName, std::move(detail)};
        ui_event.isError = event.isError;
        enqueue(std::move(ui_event));
    }
    if (event.type == AgentEvent::Type::MessageEnd && event.message.role == Role::Assistant)
    {
        if (event.message.stopReason == StopReason::Error)
        {
            std::string message = event.message.errorMessage.empty() ? "AI request failed"
                                                                     : event.message.errorMessage;
            // 不预判模型能力：只有真实请求报错提到 thinking/reasoning 时才提示调整
            if (mentions_thinking(message))
            {
                message += "\n（可能是当前模型不支持该 thinking 级别：用 /thinking 调整或关闭）";
            }
            enqueue(UiEvent{UiEvent::Type::Delta,
                            "\r\n" + styled(theme_, theme_.error, "[error] " + message) + "\n", "",
                            ""});
        }
        else if (event.message.stopReason == StopReason::Aborted)
        {
            enqueue(UiEvent{UiEvent::Type::Delta,
                            "\r\n" + styled(theme_, theme_.dim, "[aborted]") + "\n", "", ""});
        }
    }
}

bool ReplEventQueue::push(Event event)
{
    constexpr size_t kMaxMergedBytes = 16 * 1024;
    if (event.type == Event::Type::Delta && event.text.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const bool wake = events_.empty();
    if (!wake && event.type == Event::Type::Delta && events_.back().type == Event::Type::Delta &&
        events_.back().text.size() + event.text.size() <= kMaxMergedBytes)
    {
        events_.back().text += event.text;
        return false;
    }
    events_.push_back(std::move(event));
    return wake;
}

std::deque<ReplEventQueue::Event> ReplEventQueue::take_all()
{
    std::deque<Event> batch;
    std::lock_guard<std::mutex> lock(mutex_);
    events_.swap(batch);
    return batch;
}

void Repl::enqueue(UiEvent event)
{
    if (!event_queue_.push(std::move(event))) return;
    // 同一批事件只需要一次通知。管道满时已经可读，只有 EINTR 需要重试。
    const char byte = 1;
    while (write(event_write_.get(), &byte, 1) < 0 && errno == EINTR)
    {
    }
}

void Repl::drain_events()
{
    for (const auto& event : event_queue_.take_all())
    {
        switch (event.type)
        {
            case UiEvent::Type::ModelsLoaded:
                model_worker_.join();
                try
                {
                    handle_models_loaded(event.models);
                }
                catch (const std::exception& error)
                {
                    std::cout << "[error] " << error.what() << std::endl;
                }
                break;
            case UiEvent::Type::ImageLoaded:
                prompt_run_ = true;
                print_delta(event.text);
                break;
            case UiEvent::Type::Delta:
                print_delta(event.text);
                break;
            case UiEvent::Type::ToolStart:
                print_tool_start(event);
                delta_col_ = 0;
                break;
            case UiEvent::Type::ToolEnd:
                print_tool_end(event);
                delta_col_ = 0;
                break;
            case UiEvent::Type::RunEnd:
                if (worker_.joinable()) worker_.join();
                streaming_ = false;
                if (delta_col_ != 0) std::cout << "\r\n";
                delta_col_ = 0;
                if (prompt_run_ && session_.last_turn_usage().totalTokens > 0)
                {
                    std::cout << format_usage_line(session_.last_turn_usage()) << std::endl;
                }
                prompt_run_ = false;
                print_status();
                break;
        }
    }
}

}  // namespace pi
