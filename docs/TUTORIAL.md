# 跟着 pi-cpp 学 C++、计算机网络和操作系统

输入 `read`，屏幕上出现 `local note`。谁读了文件？模型怎么知道读到了什么？等待回复时，为什么还能在最下面一行打字？

这份教程从打开终端开始。我们会运行仓库里的程序，沿着同一次对话找答案。第一次读可以跳过源码链接，把每章的小实验做一遍。第二次读再打开链接，用编辑器搜索文中的函数名。

[先运行程序](#第一次运行)　·　[按章节学习](#章节路线)　·　[查 C++ 写法和源码位置](tutorial/reference.md)

## 开始前先认识几个词

- **终端**是显示文字、接收键盘输入的窗口。**Shell** 是在里面读命令、启动程序的软件。后面的命令适用于 Linux、macOS 和 Windows 的 WSL 环境。
- **源代码**是人写的文本。**编译器**把 C++ 翻译成机器能执行的指令。仓库里的 `picpp` 是我们要编译的程序。
- **客户端**发请求，**服务端**接收请求并回复。两者可以在同一台电脑上运行。真正生成回答的模型通常在远端，这里先用一个只会按固定规则回复的本机服务。
- **Agent** 是程序里负责组织对话、调用工具、把结果再发给模型的部分。**REPL** 是反复读取输入、执行、显示结果的交互界面。

## 第一次运行

### 1. 找到项目

在编辑器中打开仓库目录，打开集成终端。每次复制一段 `bash` 代码，按回车执行。以 `#` 开始的行是注释。用下列命令显示当前位置和目录内容。

```bash
pwd
ls
```

应当能看到 `CMakeLists.txt`、`apps`、`include`、`src`、`docs`。如果看不到，用 `cd` 切换目录。例如仓库放在主目录下时运行 `cd ~/pi-cpp`。`~` 代表主目录，`.` 代表当前目录，`..` 代表上一级。**本教程所有 Shell 命令都从仓库根目录运行**，只有明确提示输入到 `pi>` 的内容交给程序。

### 2. 检查工具，编译客户端

```bash
c++ --version
cmake --version
python3 --version
```

需要支持 C++17 的编译器、CMake 3.16 或更高版本、OpenSSL 1.1.1 或更高版本及其开发文件。本机演示另需 Python 3.8 或更高版本，无需安装 Python 包。缺工具时先按 [项目安装说明](../README.md#构建) 操作。Ubuntu 或 Debian 可另装 `python3`。第 1、2、3 章里的小程序可以先独立练习。

```bash
cmake -S . -B build/learn -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Debug
cmake --build build/learn --parallel 2
```

看到 `Built target picpp` 或链接完成后继续。这里关掉测试，避免为第一次编译下载测试框架。第 1 章会拆解这两条命令。机器内存较小时把 `2` 换成 `1`。

### 3. 跑通一次对话

```bash
python3 docs/tutorial/lab.py ./build/learn/picpp
```

[实验脚本](tutorial/lab.py) 启动本机服务，临时创建一个只写着 `local note` 的 `note.txt`，然后运行真正的 `picpp read`。只看下面三行即可，另外两行 `[usage]` 是每轮的用量和停止原因。演示服务没有提供用量，所以数字为零。

```text
local note
POST /v1/chat/completions  last.role=user
POST /v1/chat/completions  last.role=tool
```

这里的 `POST` 表示向服务端提交数据，`/v1/chat/completions` 是接收对话的路径，`last.role` 是脚本提取的最后一条消息的身份。它从用户 `user` 变成了工具 `tool`。两次请求之间发生了什么？先猜一猜，再对着下面的图走一遍。

```text
你输入 read
  → 客户端发出第一条请求
  ← 本机服务返回“调用 read，路径为 note.txt”
  → 客户端在临时目录读取文件，把结果放进第二条请求
  ← 本机服务分两段返回 local 和 note
  → 客户端把增量写到屏幕
```

### 4. 换成自己打字

```bash
python3 docs/tutorial/lab.py ./build/learn/picpp --repl
```

在 `pi>` 后逐个输入下列内容，每行按一次回车，等本次回复结束再继续。`pi>` 是提示符，无需输入。

| 输入 | 观察 |
|---|---|
| `/help` | 终端列出命令 |
| `/memory` | 查看进程内存 |
| `你好` | 屏幕分几次显示“你好，同学！” |
| `read` | 出现工具开始、结束提示和 `local note` |
| `/context` | 估算当前对话占用的模型上下文 |
| `/quit` | 回到 Shell，看到按顺序记录的三条 POST 请求 |

实验只监听本机回环地址，使用临时工作目录、临时主目录和假密钥，结束时清理临时文件。普通文本收到固定问候，只有精确的 `read` 触发固定的文件读取。Python 在这里扮演服务端，阅读后续章节无需会写 Python。运行环境需要允许本机套接字，交互模式还需要真实终端。

**练习边界**　直接运行 `picpp` 会读取你的环境配置，真实模型可以请求写文件、运行 Shell 命令，当前程序会自动执行已启用的工具。初学阶段请用上面的脚本和示例数据，不要输入密钥或私人内容。临时目录只用来分开练习文件，进程仍持有当前用户的系统权限。

## 章节路线

| 章节 | 会学到什么 | 动手目标 |
|---|---|---|
| [1　从一行 C++ 到可执行文件](tutorial/01-build.md) | 编译、链接、库、CMake | 把一个源文件分两步变成程序 |
| [2　把一句话放进内存](tutorial/02-messages.md) | 类型、函数、容器、UTF-8 | 用项目的 `Message` 处理中文 |
| [3　谁负责释放资源](tutorial/03-lifetime.md) | 指针、引用、移动、RAII、模板与回调 | 判断哪个对象会关闭文件 |
| [4　从 main 到第一条命令](tutorial/04-startup.md) | 参数、环境变量、进程、标准输入输出 | 预测进入哪种运行模式 |
| [5　为什么输入框能固定在底部](tutorial/05-terminal.md) | 终端、按键、光标、滚动区 | 缩窄窗口，观察中文如何换行 |
| [6　等待模型时还能打字](tutorial/06-concurrency.md) | 线程、锁、原子变量、队列、事件循环 | 模拟慢启动，取消一次自动发送 |
| [7　从网址到一条安全连接](tutorial/07-sockets.md) | DNS、IP、TCP、socket、代理、TLS | 读懂连接时序与失败位置 |
| [8　从 HTTP 字节到屏幕上的字](tutorial/08-streaming.md) | HTTP/1.1、JSON、SSE、增量解析 | 把一条消息故意从中间切开 |
| [9　模型怎样调用工具](tutorial/09-agent.md) | 状态机、工具校验、并发、子 Agent | 复原两次 POST 的来龙去脉 |
| [10　文件、管道与子进程](tutorial/10-processes.md) | 路径、权限、文件描述符、fork、信号 | 亲手用管道传递字节 |
| [11　关掉程序后怎样接着聊](tutorial/11-sessions.md) | JSONL、会话树、恢复、压缩、图片 | 用三条记录推演一次分支 |
| [12　验证、调试与第一次改动](tutorial/12-practice.md) | 测试、断点、性能、内存、代码修改 | 在练习目录里加一个本地命令 |
| [附录　读源码时随手查](tutorial/reference.md) | 语法、C 库接口、各模块文件索引 | 手算菜单里能看见哪几项 |

从零起步可以每天学一章。想先解决具体问题时，按下表选入口。

| 想弄懂的现象 | 推荐顺序 |
|---|---|
| `const auto&`、`std::move`、`[this]` 看不懂 | [消息](tutorial/02-messages.md) → [生命周期](tutorial/03-lifetime.md) → [线程](tutorial/06-concurrency.md) |
| 启动速度慢、输入框滚走 | [启动](tutorial/04-startup.md) → [终端](tutorial/05-terminal.md) → [并发](tutorial/06-concurrency.md) |
| 请求发出去了，迟迟不出字 | [连接](tutorial/07-sockets.md) → [流式响应](tutorial/08-streaming.md) → [排查](tutorial/12-practice.md) |
| 为什么模型能碰到我的文件 | [工具](tutorial/09-agent.md) → [进程](tutorial/10-processes.md) → [持久化](tutorial/11-sessions.md) |

范围是这个仓库自己实现或直接使用的 C++17、网络协议与操作系统机制。第三方库讲到调用边界，例如怎样使用 OpenSSL 建立连接。需要对照模块设计和协议字段时，查阅 [技术参考](TECHNICAL.md)。

**从这里开始**　[第 1 章　从一行 C++ 到可执行文件](tutorial/01-build.md)
