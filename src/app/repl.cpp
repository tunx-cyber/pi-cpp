#include "pi/app/repl.h"

#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>

#include <iostream>
#include <stdexcept>
#include <system_error>

#include "pi/app/terminal_input.h"
#include "pi/util/scope_exit.h"

namespace pi
{
using terminal::count_newlines;
using terminal::decode_key_event;
using terminal::KeyEvent;
using terminal::stdin_has_data;

Repl::Repl(AgentSession& session, std::string cwd, Theme theme, bool show_history_on_start)
    : session_(session),
      cwd_(std::move(cwd)),
      fs_(cwd_),
      theme_(std::move(theme)),
      show_history_on_start_(show_history_on_start)
{
    int fds[2];
    if (pipe(fds) != 0) throw std::system_error(errno, std::generic_category(), "REPL pipe");
    event_read_.reset(fds[0]);
    event_write_.reset(fds[1]);
    for (const auto fd : fds)
    {
        if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
            throw std::system_error(errno, std::generic_category(), "REPL pipe flags");
    }

    // 单一订阅（构造时注册一次，避免每次 run 累积订阅导致事件重复处理）
    unsubscribe_ = session_.subscribe(
        [this](const AgentEvent& event, const std::shared_ptr<std::atomic<bool>>&)
        { handle_agent_event(event); });
}

Repl::~Repl()
{
    session_.abort();
    if (unsubscribe_) unsubscribe_();
    PosixShell::kill_all_children();
    if (worker_.joinable()) worker_.join();
}

int Repl::run()
{
    print_banner();
    if (show_history_on_start_) print_conversation();
    enter_raw_mode();
    ScopeExit restore_terminal([this]() noexcept { restore_raw_mode(); });

    while (!quit_requested_)
    {
        // 流式中不重绘提示符：否则 ^[[2K 擦行会抹掉刚输出的流式文本
        if (!streaming_)
        {
            draw_prompt();
        }

        struct pollfd fds[2];
        fds[0] = {STDIN_FILENO, POLLIN, 0};
        fds[1] = {event_read_.get(), POLLIN, 0};
        // 定期唤醒以刷新空闲提示符中的本进程内存快照。
        const int ready = poll(fds, 2, 1000);
        if (ready < 0)
        {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0)
        {
            if (!streaming_) draw_prompt();
            continue;
        }
        if (fds[1].revents & POLLIN)
        {
            char buffer[64];
            while (read(event_read_.get(), buffer, sizeof(buffer)) > 0)
            {
            }
            drain_events();
            continue;
        }
        // 终端关闭/失联：poll 会持续返回 POLLHUP，不处理就会 100% CPU 自旋且永不退出。
        const bool stdin_gone = (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
        if (fds[0].revents & POLLIN)
        {
            try
            {
                handle_input();
            }
            catch (const std::exception& error)
            {
                std::cout << "\r\n[error] " << error.what() << std::endl;
            }
        }
        if (stdin_gone)
        {
            quit_requested_ = true;
            break;
        }
    }

    session_.abort();
    PosixShell::kill_all_children();
    // 先恢复终端再 join：worker 可能还在等长任务工具收尾（尽管工具已响应 abort）。
    // 终端回到 cooked 模式后，此后的 Ctrl+C 会以 SIGINT 直接终止进程，
    // 用户不会被卡在 raw mode（raw mode 下 ISIG 关闭，Ctrl+C 是死键）。
    restore_raw_mode();
    if (worker_.joinable() && !run_finished_.load())
    {
        std::cout << "(等待运行中的任务结束，Ctrl+C 可立即退出)" << std::endl;
    }
    if (worker_.joinable()) worker_.join();
    return 0;
}

void Repl::enter_raw_mode()
{
    if (tcgetattr(STDIN_FILENO, &original_termios_) != 0)
        throw std::runtime_error("Cannot read terminal settings");
    struct termios raw = original_termios_;
    raw.c_lflag &= ~(ECHO | ICANON | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0)
        throw std::runtime_error("Cannot enter terminal raw mode");
    raw_mode_ = true;
    // 启用 CSI-u/kitty 键盘协议（flags=1：消歧义），使 Shift+Enter 等修饰键可区分。
    // 不支持的终端忽略该序列，继续发送传统字节流（Shift+Enter 不可区分，
    // 请使用 Ctrl+J 或 Option+Enter 换行）。
    std::cout << "\x1b[>1u" << std::flush;
}

void Repl::restore_raw_mode()
{
    if (!raw_mode_) return;
    raw_mode_ = false;
    // 先弹栈退出键盘协议，避免终端停留在 CSI-u 模式下影响后续 shell 输入
    std::cout << "\x1b[<u" << std::flush;
    // 恢复进入 raw mode 前的完整终端设置（含 IXON 等自定义项），而不是重建近似值。
    // 注意：不能用 TCSAFLUSH/TCSADRAIN——macOS 上它们会等待 pty 输出队列完全排空，
    // 主端无读者时（如脚本驱动）会永久阻塞在 ioctl；退出路径用 TCSANOW 立即生效。
    tcsetattr(STDIN_FILENO, TCSANOW, &original_termios_);
    std::cout << "\r\n";
}

// ---------- 输入 ----------

void Repl::handle_input()
{
    const KeyEvent key = decode_key_event();
    if (key.type == KeyEvent::Type::None) return;

    if (streaming_)
    {
        switch (key.type)
        {
            case KeyEvent::Type::Esc:
                request_abort();
                break;
            case KeyEvent::Type::Enter:  // steer：把已输入的行入队（压缩期间忽略）
                if (prompt_run_ && !line_buffer_.empty())
                {
                    session_.steer(Message::user(line_buffer_));
                    line_buffer_.clear();
                    cursor_ = 0;
                    rendered_lines_ = 1;
                    rendered_cursor_row_ = 0;
                }
                break;
            case KeyEvent::Type::CtrlC:
            {
                std::cout << "\r\n(退出确认：再按 Ctrl+C 退出，其他键取消)" << std::endl;
                if (stdin_has_data(1000))
                {
                    const KeyEvent next_key = decode_key_event();
                    if (next_key.type == KeyEvent::Type::CtrlC)
                    {
                        quit_requested_ = true;
                        session_.abort();
                    }
                    else
                    {
                        std::cout << "(已取消)" << std::endl;
                    }
                }
                else
                {
                    std::cout << "(已取消)" << std::endl;
                }
                break;
            }
            default:
                break;
        }
        return;
    }

    // 模型选择器优先接管方向键/Enter/Esc（不进入行编辑）
    if (picker_active_)
    {
        handle_picker_key(key);
        return;
    }

    switch (key.type)
    {
        case KeyEvent::Type::CtrlC:
            quit_requested_ = true;
            break;
        case KeyEvent::Type::Left:
            if (cursor_ > 0) --cursor_;
            break;
        case KeyEvent::Type::Right:
            if (cursor_ < line_buffer_.size()) ++cursor_;
            break;
        case KeyEvent::Type::Home:
            cursor_ = 0;
            break;
        case KeyEvent::Type::End:
            cursor_ = line_buffer_.size();
            break;
        case KeyEvent::Type::Up:  // 菜单打开时选择上一个命令，否则回到上一条历史
            if (command_menu_active() && !matching_commands().empty())
            {
                move_menu_selection(-1);
                break;
            }
            if (!history_.empty())
            {
                if (history_index_ == -1)
                {
                    saved_line_ = line_buffer_;
                }
                if (history_index_ < static_cast<int>(history_.size()) - 1)
                {
                    ++history_index_;
                    line_buffer_ = history_[history_.size() - 1 - history_index_];
                    cursor_ = line_buffer_.size();
                }
            }
            break;
        case KeyEvent::Type::Down:  // 菜单打开时选择下一个命令，否则到下一条历史
            if (command_menu_active() && !matching_commands().empty())
            {
                move_menu_selection(1);
                break;
            }
            if (history_index_ >= 0)
            {
                --history_index_;
                if (history_index_ >= 0)
                {
                    line_buffer_ = history_[history_.size() - 1 - history_index_];
                }
                else
                {
                    line_buffer_ = saved_line_;
                }
                cursor_ = line_buffer_.size();
            }
            break;
        case KeyEvent::Type::Enter:
            // 菜单打开时 Enter = 执行当前选中项（↑/↓ 选择，Tab 只补全不执行）
            if (command_menu_active() && !matching_commands().empty()) accept_menu_selection();
            submit_line();
            break;
        case KeyEvent::Type::ShiftEnter:  // 换行（Shift+Enter / Ctrl+J / Option+Enter）
            insert_at_cursor("\n");
            break;
        case KeyEvent::Type::Backspace:
            erase_char_before_cursor();
            break;
        case KeyEvent::Type::Tab:
            complete_command();
            break;
        case KeyEvent::Type::CtrlL:  // 清屏重绘
            std::cout << "\033[2J\033[H";
            rendered_lines_ = 1;
            rendered_extra_lines_ = 0;
            rendered_cursor_row_ = 0;
            print_banner();
            break;
        case KeyEvent::Type::CtrlP:
            cycle_model();
            break;
        case KeyEvent::Type::Char:
        {
            const bool was_menu = command_menu_active();
            insert_at_cursor(key.text);
            // 首次键入 / 时刷新用户模板命令
            if (command_menu_active() && !was_menu) refresh_template_commands();
            break;
        }
        case KeyEvent::Type::Esc:
        default:
            break;
    }
}

void Repl::insert_at_cursor(const std::string& text)
{
    line_buffer_.insert(line_buffer_.begin() + static_cast<ptrdiff_t>(cursor_), text.begin(),
                        text.end());
    cursor_ += text.size();
    menu_index_ = 0;  // 输入变化后候选列表随之变化，选中项回到第一项
}

void Repl::erase_char_before_cursor()
{
    if (cursor_ == 0) return;
    menu_index_ = 0;
    // 按 UTF-8 序列删除，避免删掉半个中文字符
    size_t start = cursor_ - 1;
    while (start > 0 && (static_cast<unsigned char>(line_buffer_[start]) & 0xC0) == 0x80)
    {
        --start;
    }
    line_buffer_.erase(start, cursor_ - start);
    cursor_ = start;
}

void Repl::submit_line()
{
    // 输出位置定位到输入区（多行）与命令菜单之下，且保持已输入的文本可见
    const size_t total_newlines = count_newlines(line_buffer_);
    const size_t cursor_row = count_newlines(line_buffer_.substr(0, cursor_));
    const int rows_below_input = static_cast<int>(total_newlines - cursor_row);
    for (int i = 0; i < rows_below_input; ++i) std::cout << "\r\n";
    // 跳过菜单/选择器占用的行（使用上次实际渲染的行数，含滚动提示行）
    const int extra_lines = rendered_extra_lines_;
    for (int i = 0; i < extra_lines; ++i) std::cout << "\r\n\033[2K";
    if (extra_lines > 0) std::cout << "\033[" << extra_lines << "A";
    std::cout << "\r\n";

    std::string line = line_buffer_;
    line_buffer_.clear();
    cursor_ = 0;
    history_index_ = -1;
    menu_index_ = 0;
    rendered_lines_ = 1;
    rendered_extra_lines_ = 0;
    rendered_cursor_row_ = 0;

    // 去掉首尾空白：纯空白行既不进历史，也不发一次空请求。
    const size_t first = line.find_first_not_of(" \t");
    if (first == std::string::npos)
    {
        return;
    }
    line = line.substr(first, line.find_last_not_of(" \t") - first + 1);

    // 记入历史（跳过连续重复）
    if (history_.empty() || history_.back() != line)
    {
        history_.push_back(line);
    }
    if (line.front() == '/')
    {
        handle_command(line);
    }
    else if (session_.model().id.empty())
    {
        // 未配置默认模型且尚未从端点取到模型：不发送空模型请求。
        std::cout << "尚未选择模型：请先运行 /model 选择（列表来自 GET /models）" << std::endl;
    }
    else
    {
        start_run(line);
    }
}

void Repl::request_abort()
{
    std::cout << "\r\n(aborting...)" << std::endl;
    session_.abort();
}

void Repl::start_run(const std::string& line)
{
    streaming_ = true;
    prompt_run_ = true;
    run_finished_.store(false);

    worker_ = std::thread(
        [this, line]
        {
            try
            {
                session_.prompt(line);
            }
            catch (const std::exception& e)
            {
                enqueue(UiEvent{UiEvent::Type::Delta, "[error] " + std::string(e.what()) + "\n", "",
                                ""});
                enqueue(UiEvent{UiEvent::Type::RunEnd, "", "", ""});
            }
            run_finished_.store(true);
        });
}

void Repl::start_compact()
{
    if (streaming_) return;
    streaming_ = true;
    prompt_run_ = false;
    run_finished_.store(false);
    std::cout << "压缩中…（Esc 取消）" << std::endl;
    worker_ = std::thread(
        [this]
        {
            std::string error;
            bool ok = false;
            try
            {
                ok = session_.compact(&error);
            }
            catch (const std::exception& e)
            {
                error = e.what();
            }
            enqueue(UiEvent{UiEvent::Type::Delta, ok ? "已压缩会话\n" : "压缩失败：" + error + "\n",
                            "", ""});
            enqueue(UiEvent{UiEvent::Type::RunEnd, "", "", ""});
            run_finished_.store(true);
        });
}

}  // namespace pi
