# 第 1 章　从一行 C++ 到可执行文件

[教程首页](../TUTORIAL.md)

**目标**　写、编译、运行一个会显示提示符的小程序，再找出真实 `picpp` 的入口。可以先做本章，再回到首页跑本机实验。

## 电脑在做哪几件事

文件保存在磁盘等持久存储设备上。运行程序时，操作系统把程序和需要的数据映射进进程的地址空间，处理器（CPU）执行指令，内存保存正在使用的数据。**进程**是程序的一次运行。同一份 `picpp` 文件可以同时启动两次，得到两个进程，各自有一份输入草稿。

文本编辑器负责写代码，终端负责运行命令。先建一个练习目录。

```bash
mkdir -p build/lesson
```

用编辑器新建 `build/lesson/hello.cpp`，以 UTF-8 编码保存下面的完整文件。以后写着“保存为”的代码都按这个办法操作。

```cpp
#include <iostream>
#include <string>

int main()
{
    std::string line;
    std::cout << "pi> " << std::flush;
    if (std::getline(std::cin, line))
    {
        std::cout << "收到 " << line << '\n';
    }
    return 0;
}
```

```bash
c++ -std=c++17 -Wall -Wextra -c build/lesson/hello.cpp -o build/lesson/hello.o
c++ build/lesson/hello.o -o build/lesson/hello
./build/lesson/hello
```

在 `pi>` 后输入 `read` 并回车。看到 `收到 read` 后程序退出。想再玩一次，运行最后一条命令即可。Shell 根据路径找到这个文件，`./` 让它从当前目录找。

## 逐行读这个程序

1. `#include` 请预处理器引入头文件。`<iostream>` 提供输入输出的声明，`<string>` 提供字符串。声明告诉编译器“这个名字代表什么”，定义给出具体实现或对象。
2. `int main()` 定义入口函数。函数有名字、参数和返回类型。圆括号里是参数，这里为空。花括号包住函数体，分号结束一条语句。
3. `std::string line;` 创建一个名叫 `line` 的字符串对象，初始为空。`std` 是标准库的命名空间，`::` 表示到这个范围里找名字。`std::string` 就是类型。
4. `std::cout` 表示标准输出。`<<` 在这里把右侧内容送到流里，连续使用能依次输出多个值。双引号包字符串，单引号里的 `'\n'` 是一个换行字符。
5. 输出往往先存到缓冲区，攒一些再交给系统。`std::flush` 要求立刻冲刷流的缓冲区。提示符后没有换行，读者仍需要马上看到它。
6. `std::getline` 从标准输入 `std::cin` 读到换行，把内容写进 `line`，丢掉分隔用的换行。`if` 判断读取是否成功，成功才执行内部语句。按一次空回车也能成功读到一个空字符串。
7. `return 0;` 把退出状态交给操作系统。Shell 通常把零当作成功。紧跟在程序结束后执行 `echo $?` 可以查看上一条命令的退出状态。

**自己改一次**　把 `if` 改成 `while`，在循环体末尾再打印提示符。重新执行两条 `c++` 命令，运行程序，输入两行。`while` 每轮重新判断条件。在空行开头按 `Ctrl+D`，终端让这次读取返回文件结束（EOF），循环结束。这样就有了一个最简 REPL。

## 为什么运行两次编译器

```text
hello.cpp  ──预处理、编译、汇编──→  hello.o  ──链接标准库等──→  hello
   源文本                           目标文件                   可执行文件
```

`-std=c++17` 选择语言版本。`-Wall -Wextra` 打开常用警告。`-c` 要求生成目标文件就停，`-o` 后面是输出文件名。目标文件已有机器指令，还可能引用别处的符号，例如标准库函数。链接器负责把这些引用和定义对应起来。运行时，系统加载器还会装入所需的动态库。

找错时先定位发生的阶段。

| 现象 | 先检查什么 |
|---|---|
| `c++: command not found` | Shell 能否在 `PATH` 里的目录中找到编译器 |
| `fatal error: ... No such file or directory` | `#include` 拼写、开发包和 `-I` 头文件搜索目录 |
| `expected ...` | 编译器给出的第一个文件名和行号，连同上一行的引号、括号和分号 |
| `undefined reference` 或 `Undefined symbols` | 链接时有没有带上函数实现所在的目标文件或库 |
| 改完代码输出没变化 | 重新构建是否成功，运行的是哪个路径下的程序 |

## 放大到整个仓库

打开 [CMakeLists.txt](../../CMakeLists.txt)，从末尾的 `add_executable(picpp apps/repl/main.cpp)` 往上找。CMake 根据描述生成构建规则，Make 或 Ninja 等工具按依赖顺序调用编译器。一个**目标**是规则里要构建或引用的单位。

```text
picpp  →  pi_app  →  pi_tools  →  pi_core  →  pi_net
             └───────────────────→ pi_core
```

箭头读作“依赖”。`pi_app` 包含界面，`pi_tools` 包含工具，`pi_core` 包含对话逻辑和会话管理，`pi_net` 包含网络。`STATIC` 表示把一组目标文件打包为静态库。链接程序时可以取出需要的实现。`PUBLIC` 的使用要求还会传给依赖者，`PRIVATE` 的使用要求只给目标自身。`pi_build_options` 这样的 `INTERFACE` 目标用于传递编译选项。

回看 [首页](../TUTORIAL.md) 的构建命令。`-S .` 指源目录，`-B build/learn` 指生成文件所在目录，`-D` 设置 CMake 选项。`Debug` 便于调试，`--parallel 2` 允许同时执行两个构建任务。修改一个 `.cpp` 后通常只需再次 `cmake --build build/learn --parallel 2`。修改公共头文件可能导致很多源文件重新编译。

| 打开哪里 | 读什么 |
|---|---|
| [apps/repl/main.cpp](../../apps/repl/main.cpp) | 谁先被调用 |
| [include/pi](../../include/pi) | 按模块放置的头文件，找类型和函数声明 |
| [src](../../src) | 对应的 `.cpp` 实现。工程在配置时检查这里有没有误放的头文件 |
| [third_party](../../third_party) | 随仓库提供的 JSON 和图片处理库 |
| [tests](../../tests) | 给定输入后，程序应当怎样表现 |

一个 `.cpp` 连同它包含的头文件经预处理后形成一个**翻译单元**。头文件里的 `#pragma once` 避免同一单元反复引入同一份定义。定义在头文件的普通自由函数常写 `inline`，允许符合规则的相同定义出现在多个翻译单元。编译器能否把调用展开是另一个优化决定。

**自测**　只运行第一条带 `-c` 的命令，刚改的提示符会出现在原来的 `hello` 里吗？

<details><summary>核对答案</summary>

只更新了 `hello.o`。还要链接生成新的 `hello`，再启动它。运行中的旧进程也不会自动加载这次修改。

</details>

---

下一章 [把一句话放进内存](02-messages.md)
