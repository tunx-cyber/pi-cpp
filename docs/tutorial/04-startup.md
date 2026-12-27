# 第 4 章　从 main 到第一条命令

[教程首页](../TUTORIAL.md)

**目标**　跟随一次启动，从操作系统交给程序的参数走到 `Repl::submit_line`。先学会用断点之外的方法预测分支。

## 入口拿到了什么

打开 [apps/repl/main.cpp](../../apps/repl/main.cpp)，先看最下面的 `main`，再回到开头的 `run_app`。Shell 拆好命令行，操作系统把参数、环境和已打开的描述符交给新程序。

假设命令行是 `./build/learn/picpp "hello world"`。这里只用来读参数，实际运行仍用本机实验脚本。

```text
argc = 2
argv[0] → "./build/learn/picpp\0"
argv[1] → "hello world\0"
argv[2] → nullptr
```

`argc` 是参数数量，包含程序名。`char** argv` 可以理解成指向一组字符串指针的指针。每个 C 风格字符串用值为零的字节 `'\0'` 标记结尾。Shell 把引号内的空格留在同一参数中，引号本身通常不传入。项目把 `argv[i]` 转成 `std::string` 再比较。

`for (int i = 1; i < argc; ++i)` 依次处理参数。遇到 `--image` 后，`argv[++i]` 先把下标移到路径再取值。`--resume` 会取紧随其后的非选项参数作为会话 ID。比如 `--resume abc "你好"` 的 `abc` 是 ID，`--resume "你好"` 中的“你好”也会被当作 ID。位置参数只取第一个可用的提示词，多个词要用引号包住。

## 怎样知道用户坐在终端前

Unix 进程按约定有三条标准通道。系统按编号识别它们。C++ 流在这些通道上提供格式化、缓冲等功能。

| 编号 | 常量 | C++ 流 | 通常连接 |
|---:|---|---|---|
| 0 | `STDIN_FILENO` | `std::cin` | 键盘输入 |
| 1 | `STDOUT_FILENO` | `std::cout` | 终端显示 |
| 2 | `STDERR_FILENO` | `std::cerr` | 错误信息 |

用第 1 章的程序试一下。竖线让 Shell 把左边程序的标准输出接到右边的标准输入，这就是管道。`>` 把标准输出改接到文件，已有同名文件会被覆盖。

```bash
printf 'read\n' | ./build/lesson/hello
printf 'read\n' | ./build/lesson/hello > build/lesson/output.txt
cat build/lesson/output.txt
```

看入口里的两行判断。

```cpp
const bool piped_stdin = !isatty(STDIN_FILENO);
const bool one_shot = piped_stdin || !prompt.empty() || !image_paths.empty();
```

`isatty` 检查描述符是否连到终端设备。普通文件重定向也会让这里的 `piped_stdin` 为真。按表逐行代入。

| 标准输入 | 位置提示词 | 图片 | 结果 |
|---|---|---|---|
| 终端 | 无 | 无 | 交互模式，单独带 `--resume` 也能交互 |
| 终端 | 有 | 任意 | 一次性发送提示词和可用图片 |
| 管道 | 无 | 任意 | 读到 EOF，尝试用读到的文本作为提示词 |
| 管道 | 有 | 任意 | 使用位置提示词 |
| 终端 | 无 | 有 | 进入一次性分支，因缺少文本报 `no prompt provided` |

一次性模式里，程序订阅事件，把文本增量写到 `cout` 并冲刷，助手消息结束就打印 `[usage]`。这解释了首页为什么出现两行用量。空输入会提前返回 1。模型返回的失败还可能表现在 `stop=error` 和错误消息里，排查时也看输出。

## 配置怎样进入对象

`getcwd(buf, sizeof(buf))` 把工作目录写入本地字符数组。`sizeof(buf)` 在这里是数组实际占用的字节数。当前工作目录决定相对路径从哪里解释。即使可执行文件放在 `build/learn`，它也可以在另一目录中运行。

[Settings::load](../../src/app/settings.cpp) 先读配置，再按键取值。对于同一个键，优先使用非空进程环境变量，然后查从工作目录向上找到的最近一份 `.env`，再查 `~/.pi-cpp/.env`，最后保留代码默认值。比如 Shell 中 `export PI_MODEL=classroom` 会影响这个 Shell 以后启动的子进程。实验脚本单独构造子进程环境，无需你设置这些变量。

| 配置 | 在这条路径里的作用 |
|---|---|
| `PI_BASE_URL` | 指定模型服务地址。只有协议和主机时补 `/v1`，已有路径则保留 |
| `PI_API_KEY` | 对话密钥，空时再查 `OPENAI_API_KEY`。本机脚本只传假值 |
| `PI_MODEL`、`PI_THINKING` | 预选模型和思考级别。恢复已有会话时还会加载存过的选择 |
| `PI_SESSIONS_ROOT` | 历史会话存放的根目录 |
| `PI_THEME`、`NO_COLOR` | 设置主题，进程环境里非空的 `NO_COLOR` 强制单色 |

再看 [AgentSession 的构造函数](../../src/app/agent_session.cpp)。`settings_` 持有配置，`fs_` 负责文件操作，`repo_` 管会话存储，`harness_` 把系统提示、技能、模型传输和 Agent 组合起来。构造成员的顺序由类里**成员声明的顺序**决定。启动时还会新建或恢复会话，装入编码工具。

## 输入一行后走哪条路

在 `--repl` 实验里，分别输入 `/help`、`read`、`/quit`。看退出后的请求条数。

1. [Repl::run](../../src/app/repl.cpp) 显示提示符，等到有输入，`handle_input` 根据按键修改 `line_buffer_`。
2. 空闲时按回车，`submit_line` 去掉首尾空格和制表符。空行直接返回。命令历史会跳过连续重复项。
3. 开头是 `/` 时查 [handle_command](../../src/app/repl_commands.cpp)。`/help` 在本机生成帮助，`/quit` 要求退出。`/model` 可能拉取远端列表，用户模板可能展开成提示词。判断是否联网要继续看具体分支。
4. 普通文本进入 `start_run`，由工作线程执行 `session_.prompt(line)`。固定的 `read` 示例会产生两次 POST。回复期间再按回车还有排队逻辑，见第 6 章。

**自测**　只把程序的标准输出重定向到文件，保留终端作为标准输入，且没有参数，能让程序自动进入一次性模式吗？

<details><summary>核对答案</summary>

不能。判断里检查的是描述符 0。交互界面的控制序列反而可能被写进文件。要观察一次性模式，直接使用首页第 3 步即可。

</details>

---

上一章 [谁负责释放资源](03-lifetime.md)　·　下一章 [为什么输入框能固定在底部](05-terminal.md)
