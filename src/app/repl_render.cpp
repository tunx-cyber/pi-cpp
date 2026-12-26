#include <iostream>

#include "pi/app/conversation_format.h"
#include "pi/app/repl.h"
#include "pi/app/terminal_input.h"

namespace pi
{
using terminal::count_newlines;
using terminal::display_width;

namespace
{

constexpr const char* kBanner =
    "pi-cpp — C++ terminal agent (pi 移植版)\n"
    "输入 / 唤起命令菜单（↑/↓ 选择 Tab 补全 Enter 执行）。Enter=提交  "
    "Shift+Enter/Ctrl+J/Option+Enter=换行\n"
    "/model = 上下键选择模型。流式中：Enter=steer Esc=abort Ctrl+C=退出（确认）"
    "Ctrl+P=切模型 Ctrl+L=重绘\n";

std::string status_text(const AgentSession& session, const ProcessMemoryUsage& memory,
                        const ProcessMemoryUsage& peak_memory)
{
    const ModelInfo model = session.model();
    std::string thinking = to_string(session.thinking_level());
    // 未配置模型且端点未就绪时，明确显示"未选择"，避免让人误以为在用某个默认模型。
    const std::string model_id = model.id.empty() ? "未选择" : model.id;
    std::string out = "[model=" + model_id + "] [thinking=" + thinking + "]";
    out += " [mem " + format_process_memory(memory);
    if (peak_memory.hasResident)
    {
        out += " peak=" + format_memory_bytes(peak_memory.residentBytes);
    }
    out += "]";
    return out;
}

}  // namespace

void Repl::print_banner() { std::cout << kBanner << std::endl; }

ProcessMemoryUsage Repl::sample_memory()
{
    const ProcessMemoryUsage current = sample_process_memory();
    if (current.hasResident &&
        (!peak_memory_.hasResident || current.residentBytes > peak_memory_.residentBytes))
    {
        peak_memory_.residentBytes = current.residentBytes;
        peak_memory_.hasResident = true;
    }
    return current;
}

void Repl::print_status()
{
    std::cout << styled(theme_, theme_.dim, status_text(session_, sample_memory(), peak_memory_))
              << std::endl;
}

void Repl::print_conversation()
{
    std::cout << format_conversation(session_.messages(), theme_);
    std::cout.flush();
}

void Repl::clear_rendered_area()
{
    // 回到渲染区域首行行首：光标当前位于输入区第 rendered_cursor_row_ 行。
    if (rendered_cursor_row_ > 0) std::cout << "\033[" << rendered_cursor_row_ << "A";
    std::cout << "\r";
    // 逐行清除上次渲染的内容（提示行 + 多行输入 + 菜单/选择器）
    for (int i = 0; i < rendered_lines_; ++i)
    {
        std::cout << "\033[2K";
        if (i + 1 < rendered_lines_) std::cout << "\033[1B";
    }
    std::cout << "\r";
    if (rendered_lines_ > 1) std::cout << "\033[" << (rendered_lines_ - 1) << "A";
    std::cout << "\r";
}

void Repl::print_above_prompt(const std::string& text)
{
    clear_rendered_area();
    rendered_lines_ = 1;
    rendered_extra_lines_ = 0;
    rendered_cursor_row_ = 0;
    std::cout << text << "\n" << std::flush;
}

void Repl::draw_prompt()
{
    const ProcessMemoryUsage memory = sample_memory();

    // 输入区下方的内容：模型选择器优先，其次是命令菜单（仅空闲且以 / 开头）。
    std::vector<std::string> extra_lines;
    if (picker_active_)
    {
        extra_lines = picker_lines();
    }
    else if (command_menu_active())
    {
        extra_lines = command_menu_lines();
    }
    const int extra_count = static_cast<int>(extra_lines.size());
    const int total_lines = 1 + static_cast<int>(count_newlines(line_buffer_)) + extra_count;

    // 1) 清除上一次渲染的区域，回到提示行行首
    clear_rendered_area();

    // 2) 渲染提示符与输入内容
    const std::string prompt_text = "[mem " + format_process_memory(memory) + "] pi> ";
    std::cout << styled(theme_, theme_.prompt, prompt_text) << line_buffer_;

    // 3) 渲染输入区下方的内容（命令菜单 / 模型选择器）
    for (const auto& line : extra_lines) std::cout << "\r\n\033[2K" << line;

    // 4) 光标定位：按「行 + 显示宽度」回到光标位置（多行输入与全角字符感知）。
    //    首行还要加上提示符前缀的宽度（\r 回到的是该行第 0 列）。
    const size_t line_start = [&]
    {
        if (cursor_ == 0) return size_t{0};
        const size_t pos = line_buffer_.rfind('\n', cursor_ - 1);
        return pos == std::string::npos ? size_t{0} : pos + 1;
    }();
    const size_t col = display_width(line_buffer_.substr(line_start, cursor_ - line_start));
    const size_t row = count_newlines(line_buffer_.substr(0, cursor_));
    const int lines_above = total_lines - 1 - static_cast<int>(row);
    if (lines_above > 0) std::cout << "\033[" << lines_above << "A";
    std::cout << "\r";
    const size_t target_col = col + (row == 0 ? display_width(prompt_text) : 0);
    if (target_col > 0) std::cout << "\033[" << target_col << "C";

    rendered_lines_ = total_lines;
    rendered_extra_lines_ = extra_count;
    rendered_cursor_row_ = static_cast<int>(row);
    std::cout.flush();
}

void Repl::print_tool_start(const UiEvent& event)
{
    const auto label =
        (event.toolName == "bash" || event.toolName == "edit") && !event.detail.empty()
            ? "[tool:" + event.toolName + "] " + event.detail
            : "[tool] " + event.toolName + " ...";
    std::cout << "\r\n\033[2K" << styled(theme_, theme_.tool, label) << std::endl;
}

void Repl::print_tool_end(const UiEvent& event)
{
    if (event.toolName == "edit" && !event.detail.empty())
    {
        std::cout << event.detail << std::endl;
    }
    else if (event.toolName == "bash" && !event.detail.empty())
    {
        // 截断输出：前 600 字符或前 15 行，以较短行数为准
        constexpr size_t kMaxChars = 600;
        constexpr int kMaxLines = 15;
        std::string truncated = event.detail;
        if (truncated.size() > kMaxChars)
        {
            truncated.resize(kMaxChars);
        }
        int line_count = 0;
        for (char c : truncated)
        {
            if (c == '\n') ++line_count;
        }
        if (line_count > kMaxLines)
        {
            size_t pos = 0;
            for (int i = 0; i < kMaxLines && pos < truncated.size(); ++pos)
            {
                if (truncated[pos] == '\n') ++i;
            }
            truncated.resize(pos);
        }
        std::cout << truncated;
        if (truncated.size() < event.detail.size())
            std::cout << "\n(truncated, total " << event.detail.size() << " chars)";
        std::cout << std::endl;
    }
    std::cout << "\r\033[2K"
              << styled(theme_, event.isError ? theme_.error : theme_.tool,
                        "[tool] " + event.toolName + (event.isError ? " failed" : " done"))
              << std::endl;
}

}  // namespace pi
