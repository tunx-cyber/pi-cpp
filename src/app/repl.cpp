#include "pi/app/repl.h"

#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>

#include <iostream>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "pi/app/images.h"
#include "pi/app/terminal_input.h"
#include "pi/util/scope_exit.h"

namespace pi
{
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
        [this](const AgentEvent& event, const std::shared_ptr<std::atomic<bool>>& signal)
        {
            if (event.type == AgentEvent::Type::AgentStart && abort_requested_.load() && signal)
                signal->store(true);
            handle_agent_event(event);
        });
}

Repl::~Repl()
{
    request_abort();
    model_abort_->store(true);
    if (model_worker_.joinable()) model_worker_.join();
    if (unsubscribe_) unsubscribe_();
    PosixShell::kill_all_children();
    if (worker_.joinable()) worker_.join();
}

int Repl::run()
{
    if (session_.model().id.empty())
        request_models(ModelAction::Discover);
    else
        print_current_model();
    print_banner();
    if (show_history_on_start_) print_conversation();
    enter_raw_mode();
    ScopeExit restore_terminal([this]() noexcept { restore_raw_mode(); });

    focus_output();
    bool redraw = true;
    while (!quit_requested_)
    {
        draw_prompt(redraw);
        struct pollfd fds[2];
        fds[0] = {STDIN_FILENO, POLLIN, 0};
        fds[1] = {event_read_.get(), POLLIN, 0};
        // 定期刷新内存快照，窗口大小改变时即使没有输入也会重新布局。
        const int ready = poll(fds, 2, 1000);
        const int poll_error = errno;
        focus_output();
        redraw = true;
        if (ready < 0)
        {
            if (poll_error == EINTR) continue;
            break;
        }
        if (ready == 0) continue;
        if (fds[1].revents & POLLIN)
        {
            char buffer[64];
            while (read(event_read_.get(), buffer, sizeof(buffer)) > 0)
            {
            }
            drain_events();
            // 流式增量只改变上方输出，避免每个 token 都重绘输入区。
            redraw = !streaming_;
        }
        // 终端关闭/失联：poll 会持续返回 POLLHUP，不处理就会 100% CPU 自旋且永不退出。
        const bool stdin_gone = (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
        if (fds[0].revents & POLLIN)
        {
            redraw = true;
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

    request_abort();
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
    reset_scroll_region();
    // 弹栈退出键盘协议，避免终端停留在 CSI-u 模式下影响后续 shell 输入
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

    // 等待默认模型时，草稿仍留在输入框。编辑后需要重新确认，避免误发修改后的内容。
    if (send_when_ready_)
    {
        if (key.type == KeyEvent::Type::Enter) return;
        send_when_ready_ = false;
        std::cout << "已取消自动发送，输入已保留" << std::endl;
        if (key.type == KeyEvent::Type::Esc) return;
    }

    if (streaming_)
    {
        switch (key.type)
        {
            case KeyEvent::Type::Esc:
                std::cout << "\r\n(aborting...)" << std::endl;
                delta_col_ = 0;
                request_abort();
                return;
            case KeyEvent::Type::Enter:  // steer：把已输入的行入队（压缩期间忽略）
                if (prompt_run_ && !line_buffer_.empty())
                {
                    session_.steer(Message::user(line_buffer_));
                    line_buffer_.clear();
                    cursor_ = 0;
                    history_index_ = -1;
                }
                return;
            case KeyEvent::Type::CtrlC:
            {
                std::cout << "\r\n(退出确认：再按 Ctrl+C 退出，其他键取消)" << std::endl;
                if (stdin_has_data(1000))
                {
                    const KeyEvent next_key = decode_key_event();
                    if (next_key.type == KeyEvent::Type::CtrlC)
                    {
                        quit_requested_ = true;
                        request_abort();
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
                delta_col_ = 0;
                return;
            }
            case KeyEvent::Type::CtrlP:
            case KeyEvent::Type::Tab:
                return;
            default:
                break;  // 回复过程中仍可编辑下一条消息
        }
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
            cursor_ = terminal::previous_character(line_buffer_, cursor_);
            break;
        case KeyEvent::Type::Right:
            cursor_ = terminal::next_character(line_buffer_, cursor_);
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
            delta_col_ = 0;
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
            if (model_action_ != ModelAction::Discover)
            {
                model_action_ = ModelAction::Discover;
                std::cout << "已取消选择" << std::endl;
            }
            break;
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
    const size_t start = terminal::previous_character(line_buffer_, cursor_);
    line_buffer_.erase(start, cursor_ - start);
    cursor_ = start;
}

void Repl::submit_line()
{
    const size_t first = line_buffer_.find_first_not_of(" \t");
    if (first != std::string::npos && line_buffer_[first] != '/' && model_worker_.joinable() &&
        (session_.model().id.empty() || model_action_ == ModelAction::Verify ||
         model_action_ == ModelAction::Cycle))
    {
        if (model_action_ == ModelAction::Pick) model_action_ = ModelAction::Discover;
        send_when_ready_ = true;
        std::cout << "模型就绪后自动发送，Esc 取消" << std::endl;
        return;
    }

    // 新命令或新一轮对话取代尚未完成的选择操作。
    model_action_ = ModelAction::Discover;
    std::string line = line_buffer_;
    line_buffer_.clear();
    cursor_ = 0;
    history_index_ = -1;
    menu_index_ = 0;

    // 去掉首尾空白：纯空白行既不进历史，也不发一次空请求。
    if (first == std::string::npos)
    {
        return;
    }
    line = line.substr(first, line.find_last_not_of(" \t") - first + 1);

    // 收起菜单与多行编辑区，先把已提交的消息写进上方的滚动区。
    draw_prompt();
    focus_output();
    std::cout << styled(theme_, theme_.prompt, "pi> ") << line << std::endl;

    // 记入历史（跳过连续重复）
    if (history_.empty() || history_.back() != line)
    {
        history_.push_back(line);
    }
    if (line.front() == '/')
    {
        handle_command(line);
    }
    else
    {
        start_run(line);
    }
}

void Repl::request_abort()
{
    abort_requested_.store(true);
    session_.abort();
}

void Repl::start_run(const std::string& line, std::string image_path)
{
    if (!require_model()) return;
    streaming_ = true;
    prompt_run_ = image_path.empty();
    abort_requested_.store(false);
    run_finished_.store(false);

    worker_ = std::thread(
        [this, line, image_path = std::move(image_path)]
        {
            try
            {
                if (image_path.empty())
                {
                    session_.prompt(line);
                }
                else
                {
                    auto image = load_image_as_block(image_path);
                    if (abort_requested_.load())
                        enqueue({UiEvent::Type::Delta, "[aborted]\n", "", ""});
                    else if (!image)
                        enqueue(
                            {UiEvent::Type::Delta, "无法加载图片：" + image_path + "\n", "", ""});
                    else
                    {
                        enqueue({UiEvent::Type::ImageLoaded,
                                 "已加载图片（" + std::to_string(image->data.size() / 1024) +
                                     " KB base64）\n",
                                 "", ""});
                        std::vector<ContentBlock> images;
                        images.push_back(std::move(*image));
                        session_.prompt(line, std::move(images));
                    }
                }
            }
            catch (const std::exception& e)
            {
                enqueue({UiEvent::Type::Delta, "[error] " + std::string(e.what()) + "\n", "", ""});
            }
            // 读取失败或在准备阶段取消时不会收到 AgentEnd，由 worker 统一收尾。
            run_finished_.store(true);
            enqueue({UiEvent::Type::RunEnd, "", "", ""});
        });
}

void Repl::start_compact()
{
    if (streaming_ || !require_model()) return;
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
