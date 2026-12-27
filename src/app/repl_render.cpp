#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <iostream>
#include <string_view>

#include "pi/app/conversation_format.h"
#include "pi/app/repl.h"
#include "pi/app/selection.h"
#include "pi/app/terminal_input.h"

namespace pi
{
using terminal::display_width;

namespace
{

constexpr const char* kBanner =
    "pi-cpp — C++ terminal agent (pi 移植版)\n"
    "输入 / 唤起命令菜单（↑/↓ 选择 Tab 补全 Enter 执行）。Enter=提交  "
    "Shift+Enter/Ctrl+J/Option+Enter=换行\n"
    "/model 或 Ctrl+P 切模型，Ctrl+L 重绘。回复中可继续输入，"
    "Enter=排队发送 Esc=中止 Ctrl+C=退出（确认）\n";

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

struct InputLayout
{
    std::vector<std::string> lines;
    size_t cursor_row = 0;
    size_t cursor_col = 0;
};

InputLayout layout_input(std::string_view text, size_t cursor, const std::string& prefix,
                         size_t cols)
{
    InputLayout input;
    input.lines.push_back(prefix);
    size_t col = display_width(prefix);
    // 显式折行，避免写满终端最后一列后自动滚屏。宽字符不能切在两行之间。
    for (size_t i = 0; i <= text.size();)
    {
        const size_t end = terminal::next_character(text, i);
        const auto ch = text.substr(i, end - i);
        const size_t width = display_width(ch);
        if (ch != "\n" && (col == cols || col + width > cols))
        {
            input.lines.emplace_back();
            col = 0;
        }
        if (i == cursor)
        {
            input.cursor_row = input.lines.size() - 1;
            input.cursor_col = std::min(col, cols - 1);
        }
        if (i == text.size()) break;
        if (ch == "\n")
        {
            input.lines.emplace_back();
            col = 0;
        }
        else
        {
            input.lines.back() += ch;
            col += width;
        }
        i = end;
    }
    return input;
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
    std::cout << format_conversation(*session_.message_snapshot(), theme_);
    std::cout.flush();
}

void Repl::focus_output()
{
    struct winsize size
    {
    };
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
    const size_t rows = size.ws_row ? size.ws_row : 24;
    const size_t cols = size.ws_col ? size.ws_col : 80;
    if (rows == terminal_rows_ && cols == terminal_cols_)
    {
        std::cout << "\0338";
        return;
    }

    if (terminal_rows_ != 0)
    {
        // 缩放后保存的绝对坐标可能指向旧消息。从当前编辑光标回退，清除旧输入区。
        size_t above = input_col_ / cols;
        for (size_t width : rows_above_cursor_) above += width ? (width - 1) / cols + 1 : 1;
        std::cout << "\r";
        if (above > 0) std::cout << "\033[" << above << "A";
        std::cout << "\033[J\033[1A";
        if (delta_col_ != 0)
        {
            delta_col_ = (delta_col_ - 1) % cols + 1;
            std::cout << "\033[" << std::min(delta_col_ + 1, cols) << "G";
        }
        std::cout << "\0337\033[r\0338";
    }
    terminal_rows_ = rows;
    terminal_cols_ = cols;
    output_rows_ = 0;
}

void Repl::reset_scroll_region()
{
    if (output_rows_ == 0) return;
    // DECSTBM 会把光标移回左上角，保留原来的输出位置。
    std::cout << "\0337\033[r\033[" << output_rows_ + 1 << ";1H\033[J\0338";
}

void Repl::draw_prompt(bool redraw)
{
    if (!redraw && output_rows_ >= 2)
    {
        std::cout << "\0337\033[" << output_rows_ + rows_above_cursor_.size() + 1 << ";"
                  << input_col_ + 1 << "H" << std::flush;
        return;
    }
    const size_t rows = terminal_rows_;
    const size_t cols = terminal_cols_;

    std::string prefix = "[mem " + format_process_memory(sample_memory()) + "] pi> ";
    if (display_width(prefix) + 2 > cols) prefix = cols >= 6 ? "pi> " : "";
    const auto input =
        layout_input(line_buffer_, cursor_, styled(theme_, theme_.prompt, prefix), cols);

    // 至少给输出留两行（滚动区域的最小高度）。超长输入只显示光标附近的行。
    const size_t capacity = rows > 2 ? rows - 2 : 1;
    const auto visible = selection_window(input.lines.size(), input.cursor_row, capacity);
    const size_t menu_rows = std::min(capacity - visible.visible, rows / 2);
    std::vector<std::string> menu;
    if (picker_active_)
        menu = picker_lines(menu_rows);
    else if (command_menu_active())
        menu = command_menu_lines(menu_rows);

    const size_t height = menu.size() + visible.visible;
    const bool adjust = output_rows_ != rows - height || output_rows_ < 2;
    if (adjust)
    {
        reset_scroll_region();
        // IND 保持列号，只在输出已接近底部时向上滚动，为输入区腾出空间。
        for (size_t i = 0; i < height; ++i) std::cout << "\033D";
        std::cout << "\033[" << height << "A";
        output_rows_ = rows - height;
    }

    std::cout << "\0337";
    if (adjust && output_rows_ >= 2) std::cout << "\033[1;" << output_rows_ << "r";

    size_t row = output_rows_ + 1;
    const size_t target = row + menu.size() + input.cursor_row - visible.offset;
    rows_above_cursor_.clear();
    const auto draw_row = [&](const std::string& line)
    {
        if (row < target) rows_above_cursor_.push_back(display_width(line));
        std::cout << "\033[" << row++ << ";1H\033[2K" << line;
    };
    for (const auto& line : menu) draw_row(line);
    for (size_t i = visible.offset; i < visible.offset + visible.visible; ++i)
        draw_row(input.lines[i]);
    input_col_ = input.cursor_col;
    std::cout << "\033[" << target << ";" << input_col_ + 1 << "H" << std::flush;
}

void Repl::print_delta(const std::string& text)
{
    // 部分终端（如 tmux）恢复光标时丢失“下一字符才换行”的状态。
    // 上一块恰好写满一行时，显式换行，避免下一块覆盖最右列。
    if (text.empty()) return;
    if (delta_col_ == terminal_cols_ && text.front() != '\n' && text.front() != '\r')
        std::cout << "\r\n";
    const std::string_view view = text;
    for (size_t i = 0; i < view.size();)
    {
        const size_t end = terminal::next_character(view, i);
        if (view[i] == '\n' || view[i] == '\r')
            delta_col_ = 0;
        else
        {
            const size_t width = display_width(view.substr(i, end - i));
            if (delta_col_ + width > terminal_cols_) delta_col_ = 0;
            delta_col_ += width;
        }
        i = end;
    }
    std::cout << text;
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
