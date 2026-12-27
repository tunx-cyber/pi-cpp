# 第 3 章　谁负责释放资源

[教程首页](../TUTORIAL.md)

**目标**　看到一个参数时，能判断它是副本、借用还是接管资源。看到提前返回时，能找出谁来清理。

## 同一个值可以怎样传给函数

运行时，进程用地址标识内存位置。普通局部变量通常放在调用栈上。调用函数会建立新的栈帧，返回时退出这一层。字符串、容器也可能向动态存储区（常称堆）申请空间。例如局部 `vector` 对象管理一片独立的元素存储。短字符串可能直接保存在字符串对象内部。

假设调用者有 `std::string line = "read";`。下表中每行是一个不同的函数参数，函数名省略。

| 参数 | 函数里的操作会怎样影响调用者 |
|---|---|
| `std::string s` | 用 `line` 初始化一份副本，改 `s` 不影响 `line` |
| `std::string& s` | `s` 是同一个对象的另一个名字，可以改原字符串 |
| `const std::string& s` | 只读借用。读取大对象时常用 |
| `std::string* p` | 传入 `&line` 即地址。`p` 也可为空指针 `nullptr`，先判断，再用 `*p` 取对象或 `p->size()` 调成员 |
| `std::string_view s` | 复制一段字符的起点和长度。适合短暂查看一段正文 |

`&` 出现在类型后表示引用，放在表达式前可以取地址。`*` 出现在类型里表示指针，放在表达式前可以解引用。`p->size()` 相当于 `(*p).size()`。

**借用要比被借的对象先结束使用。** 返回局部字符串的引用或视图，函数返回后就悬空了。`vector` 扩容也可能让原来的元素引用失效。[HTTP 解析器](../../src/net/http_client.cpp) 的 `pending_` 指向自己的接收数组，重新填充数组会覆盖旧字节。回调若要长期保留这些字节，就需要复制到自己的 `std::string`。

## 一份资源只关闭一次

操作系统为进程打开的文件、管道、网络连接分配整数编号，叫**文件描述符**（fd）。`close(fd)` 释放进程对它的这份引用。编号可能被下一次打开复用。只复制整数并让两个对象各关一次，有可能误关别的文件。

读 [UniqueFd](../../include/pi/util/unique_fd.h) 时先覆盖其余代码，只看这几行节选。

```cpp
explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}
~UniqueFd() { reset(); }
UniqueFd(const UniqueFd&) = delete;
UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
```

1. 同名函数是**构造函数**。冒号后是成员初始化列表，用参数 `fd` 初始化私有成员 `fd_`。`explicit` 避免把普通整数悄悄变成拥有者。`-1` 表示空，`0` 也是有效编号。
2. 带 `~` 的是**析构函数**。对象生命结束时自动调用。`reset()` 先关闭有效编号，再保存传入的新编号，默认保存 `-1`。
3. `= delete` 禁止复制构造。把 `a` 直接复制成 `b` 会在编译期被拒绝。
4. `UniqueFd&&` 在这里是右值引用，参与移动构造。`std::move(a)` 允许选择移动操作。真正转移由构造函数完成，`std::exchange` 把原编号取出来，同时把原对象改成 `-1`。`noexcept` 承诺调用不会把异常抛给上层。

`class` 默认成员私有，`struct` 默认成员公开。`public` 给调用者使用，`private` 把内部状态藏起来。这个类还定义了移动赋值和禁用的复制赋值。构造新对象与给已存在的对象赋值是两种操作。移动赋值要考虑原资源和自我赋值，源码里的 `this` 是指向当前对象的指针。析构、复制构造、复制赋值、移动构造、移动赋值合起来就是常说的“五法则”涉及的五个操作。

## 动手看一次移动

保存为 `build/lesson/owner.cpp`。`/dev/null` 是系统提供的特殊文件，打开来读会立即读到结束。

```cpp
#include <fcntl.h>
#include <iostream>
#include <utility>
#include "pi/util/unique_fd.h"

int main()
{
    pi::UniqueFd a(::open("/dev/null", O_RDONLY));
    if (a.get() < 0) return 1;
    const int before = a.get();
    {
        pi::UniqueFd b(std::move(a));
        std::cout << a.get() << ' ' << (before == b.get()) << '\n';
    }
    std::cout << "b 已离开作用域\n";
}
```

```bash
c++ -std=c++17 -Iinclude build/lesson/owner.cpp -o build/lesson/owner
./build/lesson/owner
```

第一行应是 `-1 1`。第一个数表明 `a` 已交出编号，第二个数是布尔值真。`get()` 借出一个整数，`before` 留下的整数不会延长文件寿命。内层右花括号处 `b` 自动关闭文件。换成 `std::string` 后，移动过的对象仍有效，但不能假设它一定为空。这里能断言 `-1`，依据是这个类的实现。

这种让对象生命周期管理资源的方式叫 **RAII**。局部对象一般按构造完成的逆序析构，走 `return` 或异常展开路径时同样清理。项目也把它用于锁和 [ScopeExit](../../include/pi/util/scope_exit.h)。后者以模板参数 `F` 保存可调用对象，析构时执行一次，例如退出 REPL 时恢复终端。清理代码应保证不抛异常。进程被强制杀掉时不能指望这些析构函数运行。

## 出错时要给调用者什么

- **可能没有值**　`std::optional<ThinkingLevel>` 可以装一个枚举值，也可以是 `std::nullopt`。`if (level)` 先检查存在性，再用 `*level`。这里 `*` 由类提供运算符重载，写法与取指针内容相似。`Off` 本身也是有效值。
- **成功值或错误原因**　看 [Result](../../include/pi/util/result.h)。`template <typename TValue, typename TError>` 表示用两种类型生成具体结果类型。先检查 `result.ok`，成功读 `value`，失败读 `error`。两个字段都实际存在。`Result<void, TError>` 是模板偏特化，单独处理成功时没有返回数据的情况。`[[nodiscard]]` 提醒编译器对丢弃结果发出诊断。
- **当前路径无法继续**　`throw std::runtime_error(...)` 把异常传到匹配的 `catch`，途中退出的局部对象按规则析构。在 [入口的 main](../../apps/repl/main.cpp) 看 `try` 和 `catch (const std::exception& error)`。`what()` 提供说明。网络与模型的边界还会把异常转为错误事件，让界面继续工作。

## 怎样让同一份逻辑接上不同模型

打开 [TransportAdapter](../../include/pi/ai/transport_adapter.h)，先看这三个名字。

1. `virtual ... stream_chat(...) = 0` 声明纯虚函数，规定所有实现都要提供的接口。`OpenAiCompletionsTransport : public TransportAdapter` 继承这个接口，`override` 请编译器检查确实覆盖了基类方法。通过基类指针调用时，会根据实际对象选择实现，这叫多态。基类有虚析构函数，保证通过基类销毁对象时也执行派生类析构。
2. `std::unique_ptr<Impl>` 独占动态对象，析构时释放它。头文件只声明 `class Impl;`，细节放进 [实现文件](../../src/ai/openai_transport.cpp)，这种做法常叫 PImpl。工厂返回 `std::shared_ptr<TransportAdapter>`，多个调用者能共享寿命，最后一个拥有者释放时销毁对象。共享寿命不会自动保护对象里的并发读写。
3. `using StreamEventSink = std::function<void(const StreamEvent&)>;` 给一个回调类型取别名。它可以保存一个“接收事件、无返回值”的函数或 Lambda。调用者把处理办法交给传输层，传输层每产生一次事件就调用它。

`complete_chat` 在局部创建 `result`，用 `[&result](const StreamEvent& event) { ... }` 接收最后一条完成或错误事件。中括号说明如何捕获外层变量。`[&result]` 借用，`[result]` 存一份副本，`[this]` 保存对象指针。这里的调用在 `stream_chat` 返回前完成。如果改成稍后才回调，就得重新安排 `result` 的寿命。

**自测**　把练习里 `std::move(a)` 改成 `a` 再编译。为什么编译器会提到 `deleted`？

<details><summary>核对答案</summary>

普通左值 `a` 会选择复制构造，而这个操作已被显式禁用。这条编译错误保护了“一个编号只有一个关闭者”的约定。练习后恢复 `std::move(a)`。

</details>

---

上一章 [把一句话放进内存](02-messages.md)　·　下一章 [从 main 到第一条命令](04-startup.md)
