# 第 12 章　验证、调试与第一次改动

[教程首页](../TUTORIAL.md)

**目标**　建立一条可重复的学习路径。先用测试确认观察，再读出错位置，最后改动一小处代码，自己验证结果。

## 第一关　让程序替你检查猜想

[tests/ai/sse_parser_test.cpp](../../tests/ai/sse_parser_test.cpp) 里，`TEST(测试组, 测试名)` 定义一个测试。`EXPECT_EQ(actual, expected)` 检查两个值是否相等，失败会记录问题并尽量继续。`ASSERT_EQ` 失败会停止当前测试函数，适合在读取数组元素前检查长度。`TEST_F` 还能在一组测试之间复用准备和收尾逻辑。

要构建完整测试，第一次配置通常需要 Git 和访问 GitHub 下载 GoogleTest。另用一个目录，以免覆盖首页的构建选项。`PI_WARNINGS_AS_ERRORS` 把项目编译警告提升为错误，适合在修改后检查。

```bash
cmake -S . -B build/learn-tests -DBUILD_TESTING=ON -DPI_WARNINGS_AS_ERRORS=ON
cmake --build build/learn-tests --parallel 2
(cd build/learn-tests && ctest --output-on-failure)
```

圆括号让切换目录只影响这一组命令，`&&` 表示前一条成功才执行后一条。CTest 会列出运行的测试目标。工具齐全时通常有三项。

| 名称 | 实际在测什么 |
|---|---|
| `pi_tests` | C++ 单元测试、模拟传输和本机网络等多组测试 |
| `pi_repl_test` | [Python 驱动真实终端程序](../../tests/app/repl_test.py)，模拟回环服务、键盘输入、改变窗口和慢启动 |
| `pi_tls_test` | [本机 TLS 测试](../../tests/net/tls_test.py)，用 OpenSSL 命令行生成临时证书，验证客户端如何处理证书 |

后两项需要 Python 3.8 或更高版本，TLS 测试还需 `openssl` 命令。网络测试需要系统允许本机套接字。环境中无法获取 GoogleTest 时，仍可在完成首页的无测试构建后直接运行下面的交互测试。测试脚本成功时通常不打印内容。

```bash
python3 tests/app/repl_test.py "$PWD/build/learn/picpp" && echo 'REPL 测试通过'
```

C++ 测试已编译时，可以只验证一个知识点。单引号防止 Shell 把星号当作文件名通配符。GoogleTest 把 `*` 当作“匹配任意内容”。

```bash
./build/learn-tests/pi_tests --gtest_filter='SseParserTest.*'
./build/learn-tests/pi_tests --gtest_filter='CompactionTest.EstimateTokensImageBlock'
./build/learn-tests/pi_tests --gtest_filter='SessionTest.TruncatedTailLineIsRepairedOnOpen'
./build/learn-tests/pi_tests --gtest_filter='PosixShellTest.*'
```

## 第二关　第一次定位问题

### 练习 A　两个片段怎么变成一个事件

打开 [第 8 章](08-streaming.md) 的 `build/lesson/sse.cpp`，只改动变量 `cut`。用 `wire.size()` 代替原来的表达式，先预测 `first.size()` 和 `second.size()`。用下列命令生成便于调试的程序。`-g` 带上源码位置等调试信息，`-O0` 关闭大部分优化。

```bash
c++ -std=c++17 -g -O0 -Iinclude src/ai/sse_parser.cpp build/lesson/sse.cpp -o build/lesson/sse-debug
./build/lesson/sse-debug
```

第一次已送入包含空行的完整事件，因此 `first=1`，第二次没有新字节，`second=0`。此时汉字不再显示，因为示例只遍历了 `second` 和 `finalize()` 的结果。把 `cut` 改回来，重新编译，确认恢复。

编辑器支持 C++ 调试时，可在 `SseParser::feed(const char*, size_t)` 的第一行下断点。断点会让程序在该位置暂停。单步越过 `buffer_.append` 后看 `buffer_` 的长度，再进入 `process_buffer` 看 `nl`。调用栈展示了从 `main` 经哪个重载进入此处。若没有调试器，在 `feed` 前后临时打印长度也能验证预测。

### 练习 B　判断慢在哪里

启动第 6 章的 `--repl --discover` 实验。用纸记录四个时刻。分别是提示符可见、按回车、模型就绪、看到第一段助手文字。在这个实验中，如果提交发生在列表返回之前，等待的一部分就来自列表。`read` 还要做一次工具调用，测单纯的首字时间时可以输入 `你好`。

对真实代码做计时，可在需要观察的函数内插入以下片段，并在文件顶部引入 `<chrono>` 和 `<iostream>`。把两个采样点放在要测的操作前后。调试输出不要包含密钥、完整请求或文件内容。在一次性模式练习，可避免额外输出干扰底部输入区。

```cpp
const auto begin = std::chrono::steady_clock::now();
// 把要测的操作放在两个采样点之间
const auto elapsed = std::chrono::steady_clock::now() - begin;
std::cerr << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
          << " ms\n";
```

用同一组输入，多测几次，分别记录第一次和后续结果。测量 `std::thread` 构造前后只能得到启动线程的成本。要知道工作多久完成，应在线程内取结束时刻，或者在确认它完成之后取样。

### 练习 C　内存为什么没有立刻降下来

`/memory` 显示的是正在运行的进程。操作系统把虚拟地址划成页，其中一部分当前驻留在物理内存。Linux 上 [memory_monitor.cpp](../../src/app/memory_monitor.cpp) 从 `/proc/self/status` 读取 `VmRSS` 并换算字节，macOS 用 `phys_footprint`，两种统计口径有差别。`peak` 是程序采样见过的最高值，可能漏掉瞬间的尖峰。容器清空后仍可能保留容量，分配器也可能保留释放的内存供下次使用。单次读数无法证明泄漏。

编译器还可在程序运行时插入检查代码。这些检查器称为 Sanitizer。支持时选择一个独立目录构建。以下示范地址检查，项目同时启用未定义行为检查。

```bash
cmake -S . -B build/learn-asan -DBUILD_TESTING=OFF -DPI_SANITIZER=address -DCMAKE_BUILD_TYPE=Debug
cmake --build build/learn-asan --parallel 2
python3 docs/tutorial/lab.py ./build/learn-asan/picpp
```

AddressSanitizer 能发现一些越界访问、释放后继续使用等问题，UndefinedBehaviorSanitizer 检查部分未定义行为。排查数据竞争时可另建 `build/learn-tsan` 并用 `-DPI_SANITIZER=thread`，再用 `--repl --discover` 触发后台线程。两种配置分开构建。一次运行只能检查实际执行过的路径。

## 第三关　给练习副本添加 /pid

这次要显示当前 `picpp` 的进程编号。改动只涉及命令表、分发函数和一个系统头文件。准备一份练习源码，以下复制步骤首次执行一次即可，再次复制可能覆盖自己的练习。

```bash
mkdir -p build/lesson/project
cp -R CMakeLists.txt apps src include third_party build/lesson/project/
```

打开 **`build/lesson/project/src/app/repl_commands.cpp`**，可以对照 [原文件](../../src/app/repl_commands.cpp)。做下面三处修改。

1. 在文件顶部添加系统头。`getpid` 由 POSIX 提供。

   ```cpp
   #include <unistd.h>
   ```

2. 在 `builtin_command_entries()` 的 `{"help", "显示帮助"},` 后面增加一行。`/help` 和命令菜单共用这张表。

   ```cpp
   {"pid", "显示当前进程编号"},
   ```

3. 在 `Repl::handle_command` 内，找到 `if (name == "help")`，在它前面添加分支。`name` 已去掉开头的斜线。

   ```cpp
   if (name == "pid")
   {
       std::cout << "PID " << ::getpid() << std::endl;
       return;
   }
   ```

编译并运行副本。注意传给脚本的是这次新生成的路径。

```bash
cmake -S build/lesson/project -B build/lesson/project-build -DBUILD_TESTING=OFF
cmake --build build/lesson/project-build --parallel 2
python3 docs/tutorial/lab.py ./build/lesson/project-build/picpp --repl
```

**验收**　输入 `/help` 查找新命令，再连续输入两次 `/pid`。同一进程的两次数字应当相同。最后输入 `/quit`，本机请求清单应为空。重新启动后编号可能改变。若菜单中找得到却无法执行，检查第 3 步。如果完全看不到新命令，检查运行路径和是否重新编译成功。

## 毕业自测

合上源码，尝试给另一个初学者解释下面五个问题。能画图、能指出一个源码位置就算掌握。

1. 输入 `read` 后，哪一个程序打开 `note.txt`，哪个对象把结果交给模型？
2. 为什么 `draw_prompt` 要算终端列宽，而 `Content-Length` 要数字节？
3. 为什么 UI 需要一个队列，还需要一条管道？
4. 为什么 `[DONE]` 到达之后可能还有第二次请求？
5. 一份历史文件比模型窗口长很多，恢复时怎样减少下一轮的输入？

<details><summary>核对答案与复习入口</summary>

1. 客户端的 `read` 工具打开文件，执行器把结果变成工具消息，传输适配器在下一轮把它序列化。[第 9 章](09-agent.md)
2. 屏幕按列定位，HTTP 按传输的字节划分正文。“你好”在常见终端占四列，UTF-8 编码有六字节。[第 2 章](02-messages.md)
3. 队列保存内容，管道唤醒等待键盘和事件的 `poll`。[第 6 章](06-concurrency.md)
4. 一次流只是一轮模型回答，工具结果可能需要再交给模型。[第 8 章](08-streaming.md)
5. 手动压缩成功后，重建上下文使用最近摘要和保留下来的消息。没有压缩记录时，单纯恢复不会自动生成摘要。[第 11 章](11-sessions.md)

</details>

遇到陌生语法时查 [附录和源文件索引](reference.md)，想继续看具体模块设计和协议细节时打开 [技术参考](../TECHNICAL.md)。

---

上一章 [关掉程序后怎样接着聊](11-sessions.md)　·　返回[教程首页](../TUTORIAL.md)
