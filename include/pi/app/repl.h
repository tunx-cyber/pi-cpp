#pragma once

#include <termios.h>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "pi/app/agent_session.h"
#include "pi/app/memory_monitor.h"
#include "pi/app/terminal_input.h"
#include "pi/app/theme.h"
#include "pi/harness/env.h"
#include "pi/util/unique_fd.h"

namespace pi
{

/** slash 命令条目（内建命令与用户模板共用，供命令菜单与 /help 使用）。 */
struct CommandEntry
{
    std::string name;
    std::string description;
};

/**
 * 终端 REPL：poll(stdin, event_pipe) 循环 + 行编辑 + 事件泵 + 状态栏。
 *
 * 输入（空闲）：
 * - 缓冲区首个字符为 `/` 时唤起命令菜单：↑/↓ 选择、Tab 补全、Enter 执行（实时过滤）；
 * - `/model` 打开模型选择器：↑/↓ 选择、Enter 确认、Esc/Ctrl+C 取消；
 * - Enter 提交（支持多行输入），Shift+Enter / Ctrl+J / Option+Enter 换行。
 *   Shift+Enter 依赖终端的 CSI-u/kitty 键盘协议（iTerm2/kitty/WezTerm 支持，
 *   macOS Terminal.app 不支持，请用 Ctrl+J 或 Option+Enter）；
 * - 菜单未打开时上/下方向键为历史，左/右移动光标，Backspace 按 UTF-8 字符删除。
 * 流式中可继续编辑，Enter=steer、Esc=abort、Ctrl+C=退出（确认）、Ctrl+L=重绘。
 */
class Repl
{
   public:
    Repl(AgentSession& session, std::string cwd, Theme theme = {},
         bool show_history_on_start = false);
    ~Repl();

    int run();

   private:
    /** 命令菜单/模型选择器最多显示的条目数（超出部分滚动）。 */
    static constexpr size_t kMenuMaxLines = 8;

    struct UiEvent
    {
        enum class Type
        {
            Delta,
            RunEnd,
            ToolStart,
            ToolEnd,
            ModelsLoaded,
        };
        Type type = Type::Delta;
        std::string text;
        std::string toolName;
        std::string detail;    // ToolStart=命令参数, ToolEnd=待显示的输出
        bool isError = false;  // ToolEnd：工具失败（打印 failed 而不是 done）
        RemoteModelList models{};
    };

    // ---------- 输入 ----------

    void enter_raw_mode();
    void restore_raw_mode();
    void handle_input();
    void request_abort();
    void cycle_model();
    void submit_line();
    void insert_at_cursor(const std::string& text);
    void erase_char_before_cursor();
    void handle_command(const std::string& line);
    void start_run(const std::string& line);
    /** 在 worker 线程执行手动压缩（不阻塞 UI；Esc 可取消）。 */
    void start_compact();

    // ---------- 事件 ----------

    void handle_agent_event(const AgentEvent& event);
    void enqueue(UiEvent event);
    void drain_events();

    // ---------- 渲染 ----------

    /** 保存输出光标，等待按键期间把光标放到底部输入区。 */
    void draw_prompt(bool redraw = true);
    /** 恢复上方的输出光标，并检查窗口尺寸。 */
    void focus_output();
    void reset_scroll_region();
    void print_delta(const std::string& text);
    void print_tool_start(const UiEvent& event);
    void print_tool_end(const UiEvent& event);
    void print_banner();
    void print_status();
    /** 把当前会话的完整对话回放到终端（/resume 与 --resume 启动时）。 */
    void print_conversation();
    ProcessMemoryUsage sample_memory();
    std::string help_text();

    // ---------- 命令菜单（首个字符为 / 时唤起） ----------

    bool command_menu_active() const;
    std::vector<CommandEntry> matching_commands() const;
    /** 渲染菜单行（含选中高亮与滚动窗口）。 */
    std::vector<std::string> command_menu_lines(size_t max_rows) const;
    void move_menu_selection(int delta);
    /** 把当前选中的菜单项写入输入缓冲区（不提交）。 */
    void accept_menu_selection();
    void refresh_template_commands();
    void complete_command();

    // ---------- 选择器（/model、/thinking 共用） ----------

    enum class PickerKind
    {
        Model,
        Thinking,
    };

    std::vector<std::string> picker_lines(size_t max_rows) const;
    void handle_picker_key(const terminal::KeyEvent& key);
    void open_model_picker();
    void open_thinking_picker();
    /** 打开通用列表选择器（↑/↓ 选择、Enter 确认、Esc 取消）。 */
    void open_picker(PickerKind kind, std::vector<std::string> items, std::string title);
    void close_picker(const std::string& message);
    void apply_picker_selection();
    /** 切换模型；返回给用户看的一行文本。 */
    std::string apply_model(const std::string& model_id);
    /** 切换 thinking 级别（不做模型能力校验）；返回给用户看的一行文本。 */
    std::string apply_thinking(const std::string& level_name);

    // ---------- 模型列表（OpenAI 兼容 GET /models） ----------

    enum class ModelAction
    {
        Discover,
        Pick,
        Verify,
        Cycle,
    };
    void request_models(ModelAction action, std::string model_id = {});
    void handle_models_loaded(const RemoteModelList& list);
    void print_current_model() const;
    bool require_model() const;

    AgentSession& session_;
    std::string cwd_;
    PosixFileSystem fs_;
    Theme theme_;
    bool show_history_on_start_ = false;

    // UI 状态
    std::string line_buffer_;
    size_t cursor_ = 0;
    bool streaming_ = false;
    bool prompt_run_ = false;  // 当前 worker 是 prompt 轮次（false = 压缩）
    bool raw_mode_ = false;
    bool quit_requested_ = false;
    struct termios original_termios_;  // 进入 raw mode 前的终端设置，退出时完整恢复
    size_t terminal_rows_ = 0;
    size_t terminal_cols_ = 0;
    size_t output_rows_ = 0;  // 顶部滚动区高度，余下的行留给菜单和输入
    size_t delta_col_ = 0;
    std::vector<size_t> rows_above_cursor_;  // 编辑区内光标上方各行的列数（缩放后重排用）
    size_t input_col_ = 0;
    size_t menu_index_ = 0;  // 命令菜单选中项（matching_commands 下标）
    std::vector<CommandEntry> template_commands_;  // 用户模板命令（键入 / 时刷新）

    // 选择器状态（/model、/thinking 无参数时打开）
    bool picker_active_ = false;
    PickerKind picker_kind_ = PickerKind::Model;
    std::vector<std::string> picker_items_;
    std::string picker_title_;
    size_t picker_index_ = 0;

    // 同一时刻只发一个列表请求，UI 线程按最新操作处理结果。
    std::thread model_worker_;
    std::shared_ptr<std::atomic<bool>> model_abort_ = std::make_shared<std::atomic<bool>>(false);
    ModelAction model_action_ = ModelAction::Discover;
    std::string requested_model_id_;
    bool send_when_ready_ = false;
    std::vector<std::string> remote_model_ids_;
    bool remote_models_loaded_ = false;

    // 历史记录
    std::vector<std::string> history_;
    int history_index_ = -1;
    std::string saved_line_;  // 导航前暂存当前输入

    // 事件通道：worker → UI
    std::mutex event_mutex_;
    std::deque<UiEvent> event_queue_;
    UniqueFd event_read_;
    UniqueFd event_write_;
    std::thread worker_;
    std::function<void()> unsubscribe_;  // 事件订阅句柄（析构时退订，避免悬空回调）
    std::atomic<bool> run_finished_{true};  // worker 收尾标志（退出路径用于提示用户）

    // 内存峰值监控（状态栏 /memory 命令共用）
    ProcessMemoryUsage peak_memory_;
};

}  // namespace pi
