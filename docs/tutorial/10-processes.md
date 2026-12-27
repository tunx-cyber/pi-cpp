# 第 10 章　文件、管道与子进程

[教程首页](../TUTORIAL.md)

**目标**　分清打开文件、通过管道传字节、启动新进程三件事。能回答“只等子进程结束再读输出，为什么可能永远等不到”。

## 运行目录、工作区和系统权限

`/home/me/project/note.txt` 是从根目录开始的绝对路径，`note.txt` 是相对路径。目录记录名字与文件之间的关系，符号链接用另一个路径指向目标。`.` 指当前目录，`..` 指父目录。对普通文件，读、写、执行权限分别决定能否获取内容、修改内容、作为程序执行。对目录，执行权限决定能否穿过这层目录访问里面的条目。内核按进程身份、权限等条件检查实际操作。

[ToolWorkspace](../../src/tools/workspace.cpp) 还做了程序自己的路径选择。假设当前目录是 `/home/me/project/build`，最近的 `CMakeLists.txt` 在 `/home/me/project`。

| 工具参数 | 怎样解析 |
|---|---|
| `src/app/repl.cpp` | 普通相对路径从检测到的工作区根目录拼接 |
| `../src/app/repl.cpp` | 显式以 `..` 开头，从当前工作目录拼接，再规范化 |
| 工作区内的绝对路径 | 规范化后检查它相对根目录的位置 |
| 规范化后落到工作区之外的路径 | 返回 `std::nullopt` |

程序向上寻找 `.git` 目录或 `CMakeLists.txt` 文件，找不到就使用传入的工作目录。`std::filesystem::path` 的 `/` 运算符用于拼路径，`weakly_canonical` 处理已存在部分的符号链接和路径规范化，`std::error_code` 用于检查失败。操作前检查路径仍然不能隔离整个进程，尤其是 Shell 命令拥有该用户可用的权限。运行真实模型时应考虑它能读写哪些内容、哪些输出会随下一轮请求送出。

## 一次 read 如何结束

在 [make_read_tool](../../src/tools/file_tools.cpp) 从上到下跟踪 `note.txt`。

1. `resolve` 得出路径，`lstat` 获取文件元数据，`S_ISREG` 要求普通文件。这里路径已经过前面的规范化。
2. `std::ifstream` 打开文件，`read_preview` 每次最多读取 8 KiB，逐块检查取消标记。达到 `maxLines` 指定的行数（默认 2000 行，最多 100000 行）或 256 KiB 的正文上限就停止，这样单行巨大时也只需有限内存。
3. 若后面还有内容，就标记 `[... truncated]`。字节上限落在汉字中间时，截断位置向前退到完整字符的边界。局部文件流离开作用域自动关闭。

读 [其他文件工具](../../src/tools/file_tools.cpp) 时对比三种操作。`ls` 枚举目录，`find` 寻找文件名，`grep` 检查文本内容。`edit` 在内容中查找唯一匹配再重写，`write` 能创建目录并覆盖文件。`std::ios::trunc` 打开时截短原文件，`std::ios::app` 在末尾追加。重写途中崩溃可能只留下部分内容，下一章会看到会话日志怎样处理尾行不完整的情况。

## 动手接一条管道

管道是内核维护的有容量上限的字节队列。`pipe(fds)` 成功时填入两个描述符，`fds[0]` 读，`fds[1]` 写。先只用一个进程，让数据走完整条路。

保存为 `build/lesson/pipe.cpp`。本例仅发送 1 字节，便于把注意力放在 EOF 上。产品代码还要像上一章的网络循环那样处理部分读写和中断。

```cpp
#include <iostream>
#include <unistd.h>
#include "pi/util/unique_fd.h"

int main()
{
    int fds[2];
    if (::pipe(fds) != 0) return 1;
    pi::UniqueFd reader(fds[0]);
    pi::UniqueFd writer(fds[1]);
    if (::write(writer.get(), "A", 1) != 1) return 2;
    writer.reset();

    char ch = 0;
    if (::read(reader.get(), &ch, 1) != 1) return 3;
    std::cout << "first=" << ch << '\n';
    const auto n = ::read(reader.get(), &ch, 1);
    std::cout << "second=" << n << '\n';
    return n == 0 ? 0 : 4;
}
```

```bash
c++ -std=c++17 -Iinclude build/lesson/pipe.cpp -o build/lesson/pipe
./build/lesson/pipe
```

输出应为 `first=A` 和 `second=0`。写端关闭，已经写入的 A 仍在管道中。等数据读完且所有写端都关闭，下一次读才返回 0，表示 EOF。若去掉 `writer.reset()`，第二次读可能一直阻塞，因为本进程自己仍持有写端。遇到这种情况，在普通 Shell 里按 `Ctrl+C` 结束练习。

## 从函数调用到新进程

打开 [bash_tool.cpp](../../src/tools/bash_tool.cpp) 和 [PosixShell::exec](../../src/harness/posix_shell.cpp)。工具对外叫 `bash`，实际通过 `execve("/bin/sh", ...)` 执行 `sh -c`，因此不能假设支持所有 Bash 专有语法。

在 Shell 单独运行下面的无害命令。它会打印两行，并把退出状态设为 7。`>&2` 把第二次 `printf` 的输出送到标准错误。`exit 7` 写在引号内，退出的是新启动的 Shell。

```bash
/bin/sh -c 'printf "out\n"; printf "err\n" >&2; exit 7'
echo $?
```

项目需要既得到 `out` 和 `err`，又分辨是命令返回 7，还是连 Shell 都没启动。它建立三条管道。

```text
             子进程                                      父进程 picpp
   标准输出 fd 1 ──────────── 输出管道 ────────────────→ result.stdout
   标准错误 fd 2 ──────────── 错误管道 ────────────────→ result.stderr
   启动状态写端 ─────── 失败时写入 errno，成功 exec 时关闭 → 启动检查
```

1. **准备**　父进程准备参数、环境和管道。`FD_CLOEXEC` 使描述符在成功执行新程序时自动关闭。Linux 可用 `pipe2(O_CLOEXEC)` 一步设置。项目用 `spawn_mutex` 把自己启动 Shell 时的建管和 `fork` 串行化，减少并发继承描述符的问题。
2. **fork**　一次调用产生两个执行分支。父进程拿到子进程编号 PID，子进程得到 0，失败时返回负值。子进程有独立的虚拟地址空间，系统常通过写时复制推迟实际内存复制。继承的描述符指向相同的内核资源。
3. **整理子进程**　`setpgid` 建立进程组，`dup2` 把两条管道写端分别放到 1 和 2，`chdir` 切换工作目录。多线程程序 `fork` 后，子进程只留下执行 `fork` 的线程，其他线程持有的锁可能仍是锁住的状态。因此到 `execve` 之前只做适合此时使用的少数系统操作。
4. **execve**　成功后进程继续使用同一个 PID 运行新的程序映像，不再回到原调用点。若准备或执行失败，用 `write` 把错误编号送回父进程，`_exit(127)` 直接退出。父进程先关闭自己多余的写端，启动管道正常因成功 exec 而读到 EOF 时，还需继续观察命令的最终退出状态。

## 父进程为什么边读边等

设子进程写出大量错误信息。若父进程先阻塞在 `waitpid`，错误管道写满后子进程也被阻塞，双方都无法前进。即使先把标准输出读到底，也可能被另一个写满的错误管道卡住。

项目用非阻塞读端配合 `poll` 同时盯住两条管道。每次分别抽取最多 65536 字节，让超时和取消检查有机会执行。`bash` 工具传入 120 秒超时和 256 KiB 的限制。实现对 stdout 和 stderr **各自**计算保留空间，超出的数据仍读走并累计丢弃量。`1 KiB = 1024` 字节。

`waitpid(pid, &status, WNOHANG)` 可以在子进程尚未结束时返回 0。子进程退出后，父进程获取状态并回收它，避免退出记录一直占用系统资源（僵尸进程）。此时用 `FIONREAD` 查看管道里已经缓冲的字节，收完这部分，避免后台后代进程一直持有写端导致无限等候。

| 结果 | 在代码里怎样区分 |
|---|---|
| 命令正常退出，状态为 7 | `Result.ok` 可以为真，`ExecResult.exitCode` 为 7 |
| 命令被信号终止 | 用 `WIFSIGNALED` 判断，项目按 `128 + 信号号` 编码 |
| 启动失败、执行超时、用户中止 | 走 `ExecutionError` 错误路径 |

信号是操作系统给进程的异步通知。超时或取消等清理路径中，项目对进程组发送 `SIGTERM`，短暂等待后发送 `SIGKILL`，并回收子进程。`kill(-pid, ...)` 的负号表示按进程组操作，目的是也覆盖 Shell 启动的同组后代。退出进程组的任务不在这个保证内。

**自测**　如果父进程自己忘了关闭启动状态管道的写端，子进程成功 exec 之后，父进程一定能读到 EOF 吗？

<details><summary>核对答案</summary>

不能。仍有一个写端存活。回到一字节练习，父进程忘关写端和删掉 `writer.reset()` 有同样的问题。可继续读 [PosixShell 测试](../../tests/harness/posix_shell_test.cpp)，对照取消、超时、截断和两条输出流。

</details>

---

上一章 [模型怎样调用工具](09-agent.md)　·　下一章 [关掉程序后怎样接着聊](11-sessions.md)
