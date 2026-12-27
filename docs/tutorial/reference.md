# 附录　读源码时随手查

[教程首页](../TUTORIAL.md)　·　[技术参考](../TECHNICAL.md)

读到陌生写法先停在当前这一行。找到函数名、输入和返回值，再看它读写了谁的状态。下面先做一道完整的读码题，之后的表按需查阅。

## 练习　菜单里第八项怎样保持可见

打开 [selection.h](../../include/pi/app/selection.h)，找到下列函数签名。函数签名给出了调用者和实现之间的约定。

```cpp
inline SelectionWindow selection_window(std::size_t total, std::size_t selected,
                                        std::size_t max_visible)
```

从名字 `selection_window` 往右读，三个参数依次是总数、选中的下标、最多能显示几项。往左读，结果类型是 `SelectionWindow`。向上找到同名结构体，有 `offset` 和 `visible` 两个成员。点进函数体，手算 `selection_window(10, 7, 3)`。

1. 总数是 10，合法下标是 0 到 9。`clamp_selection` 将越界的下标限制到最后一项，7 已经合法。
2. 总数 10 比最大可见数 3 大，`visible` 取 3。
3. 选中下标 7 已经超过最初可见的 0、1、2。为了让选中项出现在可见区域最后一行，`offset = 7 - 3 + 1 = 5`。
4. 可见的是下标 5、6、7，正好三项。用下面的 C++17 程序验证。

保存为 `build/lesson/window.cpp`，先确保已有 `build/lesson` 目录。

```cpp
#include <iostream>
#include "pi/app/selection.h"

int main()
{
    const auto [offset, visible] = pi::selection_window(10, 7, 3);
    for (std::size_t i = offset; i < offset + visible; ++i)
    {
        std::cout << i << '\n';
    }
}
```

```bash
c++ -std=c++17 -Iinclude build/lesson/window.cpp -o build/lesson/window
./build/lesson/window
```

`[offset, visible]` 叫**结构化绑定**，按成员顺序分别起名。这里也可以先把返回对象存成 `window`，再写 `window.offset` 和 `window.visible`。把第三个参数改成 0，程序不输出行，原因是函数开头直接返回了两个成员都为 0 的窗口。

## 一眼认出 C++ 写法

| 看到什么 | 怎样读 |
|---|---|
| `//`、`/* ... */` | 单行注释和块注释。阅读时可以先看注释，再用实现和测试核对 |
| `#pragma once`、`#include` | 头文件防重复引入、引入声明或定义。[第 1 章](01-build.md) |
| `#if defined(__linux__)`、`#ifdef PI_HAVE_ZLIB` | 编译前选择要保留的源码。前者看平台，后者由 CMake 找到 zlib 后定义 |
| `namespace pi::net`、`namespace { ... }` | 前者是嵌套命名空间，后者在当前翻译单元内使用，常放实现细节 |
| `::read`、`pi::Message::user`、`message.text_content()` | 全局命名空间的系统接口、类型上的静态成员、具体对象的方法 |
| `int x{}`、`char buf[256]{}`、`auto item = ...` | 前两项进行零初始化，后一项由右边推导类型 |
| `const`、`constexpr` | 前者限制通过这个名字修改值，后者在常量变量声明中要求可在编译期求值 |
| `static` | 类中的静态成员属于类型，函数内的静态局部对象跨调用保留，文件作用域的静态函数仅在当前翻译单元可见 |
| `break`、`continue`、`return` | 退出最近一层循环或 switch、跳到循环下一轮、退出当前函数 |
| `if (const auto x = f())` | 先得到一个局部变量，再判断它。若是 `optional`，判断有无值 |
| `if (auto it = m.find(k); it != m.end())` | C++17 先执行初始化语句，再判断条件。`it` 的作用域包括相应的 else |
| `++i`、`i++`、`i % 3` | 前两个都加一，分别给出加一后、加一前的值。最后一个求除以 3 的余数 |
| `void f()`、`auto f() -> T` | 第一个函数没有返回值，第二个把返回类型 `T` 写在参数列表后面 |
| `std::pair<A,B>`、`std::optional<T>` | 固定两个成员 `first/second`，以及可能没有值的包装类型 |
| `std::vector<const ContentBlock*>` | 由一组指向只读内容块的指针组成，实际块的所有者要活得足够久 |
| `T&`、`const T&`、`T&&` | 可修改借用、只读借用、右值引用。具体类型的移动构造见 [第 3 章](03-lifetime.md) |
| `= default`、`= delete`、`override`、`final` | 使用编译器生成的默认实现、禁止某操作、检查虚函数覆盖、禁止继续派生或覆盖 |
| `[&]`、`[this]`、`[x = std::move(x)]` | Lambda 按引用捕获用到的外层局部变量、保存当前对象指针、把值移到闭包 |
| `std::function<void(const Event&)>` | 可保存一个接受只读事件引用、没有返回值的可调用对象。类型名按场景替换 |
| `void operator()(...)` | 让对象能像函数一样被调用。可在 [ResponseBody](../../src/net/http_client.cpp) 中看到 |
| `ScopeExit cleanup(lambda)` | C++17 可以从构造参数推导类模板的参数，自动得到保存这个 Lambda 的类型 |
| `throw;`、`catch (...)`、`[[noreturn]]` | 在异常处理块中重抛当前异常、捕获任意类型异常、声明函数不会正常返回 |

### C++ 怎样调用操作系统和 C 库

`std::string`、`vector` 管理自己的存储，很多系统接口则要求“地址、长度”或一个以零结尾的字符串。做转换时先问接口会不会写、需要多少空间、用完由谁释放。

| 写法 | 用途与检查点 |
|---|---|
| `s.c_str()` | 提供结尾有零字节的只读字符序列。修改字符串后旧指针可能失效 |
| `s.data(), s.size()` | 地址和长度一起传，能处理含有零字节的正文。`string_view` 的末端不保证紧跟零字节 |
| `sizeof(buf)` | 若 `buf` 是当前作用域中的数组，得到整块字节数。数组作为普通指针参数传入函数后，指针大小无法告诉你原数组大小 |
| `ssize_t n = ::read(...)` | 返回类型有符号，可用负数表示错误。先判断 `n > 0` 再转成无符号长度 |
| `static_cast<std::size_t>(n)` | 显式数值转换。强制转换不会帮你检查范围 |
| `reinterpret_cast<char*>(raw.data())` | 在 [图片读取](../../src/app/images.cpp) 中让流把字节写入已分配的字节数组。写入长度必须在有效范围内 |
| `const_cast<char*>(...)` | [Shell 启动](../../src/harness/posix_shell.cpp) 适配 `execve` 的参数指针类型。原字符串字面量仍不可修改 |
| `errno`、`strerror`、`std::system_error` | 系统接口报告失败后立即取错误编号，再转成说明或异常。后续调用可能改变错误编号 |
| `std::istringstream`、`std::ostringstream` | 把字符串当作输入流逐行读，或把数字和文本写进内存，最后用 `str()` 取结果 |

## 按问题找对应文件

遇到长函数时，从右栏进入，先读一个类型的字段，再回到中栏找谁修改了这些字段。路径都指向当前仓库。

### 终端和应用

| 问题 | 实现 | 类型或共享逻辑 |
|---|---|---|
| 参数、环境和工作目录从哪来 | [入口](../../apps/repl/main.cpp) · [加载配置](../../src/app/settings.cpp) | [Settings](../../include/pi/app/settings.h) |
| 一次命令怎样影响会话 | [装配会话](../../src/app/agent_session.cpp) | [AgentSession](../../include/pi/app/agent_session.h) |
| 界面怎么接收增量 | [事件循环](../../src/app/repl.cpp) · [事件转换](../../src/app/repl_events.cpp) | [Repl](../../include/pi/app/repl.h) · [事件队列](../../include/pi/app/repl_events.h) |
| 按键、菜单和光标如何配合 | [键盘](../../src/app/terminal_input.cpp) · [菜单](../../src/app/repl_commands.cpp) · [绘制](../../src/app/repl_render.cpp) | [KeyEvent](../../include/pi/app/terminal_input.h) · [选择窗口](../../include/pi/app/selection.h) · [主题](../../include/pi/app/theme.h) |
| 回放文字为何有时变短 | [显示时截断](../../src/app/conversation_format.cpp) | [回放接口](../../include/pi/app/conversation_format.h) |
| 图片和资源统计怎么处理 | [图片](../../src/app/images.cpp) · [内存采样](../../src/app/memory_monitor.cpp) | [图片接口](../../include/pi/app/images.h) · [内存字段](../../include/pi/app/memory_monitor.h) · [用量格式](../../include/pi/app/usage_format.h) |

### 网络与模型

| 问题 | 实现 | 类型或共享逻辑 |
|---|---|---|
| 怎么建立连接、超时、取消 | [TCP 和 TLS](../../src/net/socket.cpp) | [Socket](../../include/pi/net/socket.h) |
| HTTP 头和正文怎样分开 | [HTTP 解析](../../src/net/http_client.cpp) | [HttpRequest 和 HttpResponse](../../include/pi/net/http_client.h) |
| 模型名怎样对应能力 | [注册表和远端查询](../../src/ai/model_registry.cpp) | [模型列表](../../include/pi/ai/model_registry.h) · [消息与模型](../../include/pi/ai/types.h) |
| C++ 对象怎样变成请求 | [字段转换](../../src/ai/openai_request.cpp) · [轻量客户端](../../src/ai/openai_mini.cpp) | [转换接口](../../include/pi/ai/openai_request.h) · [请求结构](../../include/pi/ai/openai_mini.h) |
| 收到半条回复如何处理 | [SSE](../../src/ai/sse_parser.cpp) · [事件转换](../../src/ai/openai_transport.cpp) | [SseParser](../../include/pi/ai/sse_parser.h) · [TransportAdapter](../../include/pi/ai/transport_adapter.h) |
| 工具参数解析失败怎么办 | [转义修复与合法前缀回退](../../src/ai/json_util.cpp) | [JSON 接口](../../include/pi/ai/json_util.h) |

### 对话与工具

| 问题 | 实现 | 类型或共享逻辑 |
|---|---|---|
| 怎么排队和继续下一轮 | [Agent](../../src/agent/agent.cpp) · [循环](../../src/agent/agent_loop.cpp) | [Agent 接口](../../include/pi/agent/agent.h) · [循环配置](../../include/pi/agent/agent_loop.h) · [队列](../../include/pi/agent/pending_queue.h) |
| 参数是否合法，按什么顺序执行 | [校验](../../src/agent/json_schema.cpp) · [执行器](../../src/agent/tool_executor.cpp) | [工具和事件](../../include/pi/agent/types.h) · [规则](../../include/pi/agent/json_schema.h) · [批次结果](../../include/pi/agent/tool_executor.h) |
| 如何嵌套任务 | [子 Agent](../../src/agent/subagent_tool.cpp) | [轮数和深度选项](../../include/pi/agent/subagent_tool.h) |
| 工具怎么注册，允许哪些路径 | [注册](../../src/tools/coding_tools.cpp) · [路径解析](../../src/tools/workspace.cpp) | [工具集合](../../include/pi/tools/coding_tools.h) · [工作区](../../include/pi/tools/workspace.h) |
| 谁会读写文件或运行命令 | [文件](../../src/tools/file_tools.cpp) · [命令](../../src/tools/bash_tool.cpp) · [子进程](../../src/harness/posix_shell.cpp) | [文本包装](../../include/pi/tools/text_tool.h) · [文件](../../include/pi/tools/file_tools.h) · [Shell 工具](../../include/pi/tools/bash_tool.h) |
| 抓网页与搜索怎样区分 | [联网工具](../../src/tools/web_tools.cpp) | [工具入口](../../include/pi/tools/web_tools.h) · [搜索配置](../../include/pi/tools/web_search_config.h) |

### 持久化和系统资源

| 问题 | 实现 | 类型或共享逻辑 |
|---|---|---|
| 谁把完成的消息保存起来 | [会话协调](../../src/harness/agent_harness.cpp) | [AgentHarness](../../include/pi/harness/agent_harness.h) |
| 怎样找到文件和生成 ID | [仓库](../../src/harness/jsonl_repo.cpp) · [标识生成](../../src/harness/uuid.cpp) | [仓库接口](../../include/pi/harness/jsonl_repo.h) · [标识接口](../../include/pi/harness/uuid.h) |
| 怎样重放 JSONL | [会话树](../../src/harness/session.cpp) · [编解码](../../src/harness/session_codec.cpp) | [存储接口](../../include/pi/harness/session.h) · [条目](../../include/pi/harness/session_types.h) · [编解码接口](../../include/pi/harness/session_codec.h) |
| 怎样选择摘要范围 | [切点](../../src/harness/compaction.cpp) · [生成摘要](../../src/harness/compaction_summary.cpp) | [压缩配置](../../include/pi/harness/compaction.h) |
| 哪些文本进入提示 | [技能](../../src/harness/skills.cpp) · [系统提示](../../src/harness/system_prompt.cpp) · [模板](../../src/harness/prompt_templates.cpp) | [技能定义](../../include/pi/harness/skills.h) · [提示接口](../../include/pi/harness/system_prompt.h) · [模板参数](../../include/pi/harness/prompt_templates.h) |
| 操作系统依赖怎么封装 | [文件适配](../../src/harness/env.cpp) · [系统接口](../../include/pi/harness/env.h) | [结果](../../include/pi/util/result.h) · [独占描述符](../../include/pi/util/unique_fd.h) · [作用域清理](../../include/pi/util/scope_exit.h) |

[回到教程首页](../TUTORIAL.md)
