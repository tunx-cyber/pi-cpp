# 第 6 章　等待模型时还能打字

[教程首页](../TUTORIAL.md)

**目标**　把“慢”分成几段，用一次可重复的实验区分启动、等待模型列表和等待回复。读懂一个界面线程如何处理键盘和后台两种输入。

## 让本机服务故意慢五秒

```bash
python3 docs/tutorial/lab.py ./build/learn/picpp --repl --discover
```

这次脚本没有给客户端预设模型，收到查询模型列表的请求后会等 5 秒。先看见 `pi>` 时就输入 `read` 回车，在模型就绪前按一次 Esc。观察自动发送被取消，草稿仍在。模型就绪后再按回车，看到 `local note` 后用 `/quit` 退出。来不及按键可以重跑一次。

```text
GET  /v1/models
POST /v1/chat/completions  last.role=user
POST /v1/chat/completions  last.role=tool
```

去掉 `--discover` 再运行，模型名已知，省去 GET。也可以去掉 `--repl` 保留 `--discover`，这次客户端在发第一条 POST 前等完列表，期间没有交互提示符。

| 时间段 | 发生了什么 | 哪个改变有帮助 |
|---|---|---|
| 从启动到能打字 | 读取配置、装配会话和工具、绘制提示符 | 把模型发现放到后台 |
| 回车到发出对话请求 | 可能需要等模型就绪，构造消息 | 已有模型 ID 就跳过探测 |
| 请求到第一个可显示的字 | 建连、发送、服务端处理、接收首个文本增量 | 分别测量各阶段，第 7、8 章拆开看 |
| 首字到结束 | 继续生成、工具执行、可能有后续请求 | 逐段显示，单独观察工具耗时 |

后台执行能让用户先打字。首次对话依然需要一个模型 ID。即使模型发现瞬间完成，模型生成第一段文字也可能需要等待。

## 一个进程怎样同时做几件事

**线程**是一条执行路径。同一进程的线程共享地址空间和描述符，各自有调用栈。操作系统的调度器安排哪个线程使用 CPU。单核可以轮流执行，多核可能真正同时执行。等待网络时让当前线程休眠，其他就绪线程仍然能运行。

```text
时间向下         界面线程                  model_worker_           worker_
                启动模型发现 ───────────→ GET /models
                绘制 pi>                  等服务端
                读键、修改草稿             等服务端
                收到事件 ←─────────────── ModelsLoaded
                选中模型、确认可发送
                开始一轮对话 ──────────────────────────────────→ prompt
                一边编辑下一条 ←──────────────────────────────── Delta
                收尾、显示状态 ←──────────────────────────────── RunEnd
```

在 [Repl::run](../../src/app/repl.cpp) 和 [request_models](../../src/app/repl_commands.cpp) 追踪这条路径。

- 恢复后的模型或配置已给出 ID 时，直接显示当前模型。没有 ID 时创建 `model_worker_`。列表请求的 [默认超时](../../include/pi/ai/model_registry.h) 是 10000 毫秒，[重试次数](../../src/ai/model_registry.cpp) 为零。
- [select_model_from_list](../../src/app/agent_session.cpp) 用名字排除一些明显的语音、嵌入等模型，优先选第一个看起来能对话的候选，全被排除时回退到第一项。这是启发式判断，服务端仍可能拒绝。
- `send_when_ready_` 记录用户要求稍后发送。Esc 或继续编辑能取消这个意图。列表返回后界面再次检查当前选择，防止较晚返回的结果覆盖手动选择。获取失败时保留输入。
- `/model` 主动刷新列表。如果已有请求就复用。`/model <id>` 对内置或已缓存的 ID 可以直接切换，其他 ID 走后台验证。`Ctrl+P` 优先使用缓存循环切换。
- 普通对话、`/image` 和手动压缩都由 `worker_` 执行。`[this, line, image_path = std::move(image_path)]` 保存当前对象指针和一份输入副本，并接管图片路径。处理图片和等待模型时，界面可以继续编辑草稿。对象本身必须活到线程退出。

## UI 线程为什么能同时等两个地方

`poll` 是一次等待多个描述符的系统接口。普通的阻塞 `read` 如果只等键盘，模型先回复也唤不醒它。项目给 UI 另建了一条**管道**，读端等通知，写端供工作线程唤醒界面。

1. [enqueue](../../src/app/repl_events.cpp) 调用 [事件队列](../../include/pi/app/repl_events.h) 的 `push`。工作线程持锁检查队尾。两段相邻文字合并后不超过 16 KiB 就直接拼接，遇到工具事件则另起一项，保持输出顺序。
2. 只有把空队列变成非空的线程才往管道写一个字节，第一段文字到达就能通知 UI。实际的文字、工具名等都在队列里。两个管道端都设置了 `O_NONBLOCK`，避免通知写入在管道已满时卡住。满管道本身已经可读。
3. UI 先画输入框，再调用 `poll(fds, 2, 1000)`。键盘或管道可读就能提前返回。1000 毫秒是空闲时检查窗口和内存的等待上限。返回 0 意味着超时，负值需检查 `errno`。`EINTR` 表示被信号打断，可重试。终端挂断 `POLLHUP` 要退出，否则可能空转。
4. UI 读空通知字节，`drain_events` 调用 `take_all`，在锁内用 `swap` 把队列换到局部变量，锁外绘制。这样一次唤醒能处理多条消息，慢速终端输出也不会一直占用队列锁。

## 三种同步手段分别保护什么

**互斥锁**保护一组需要一起读写的数据。多个线程无同步地访问同一内存位置、至少一个写且有非原子访问时，可能发生数据竞争，C++ 的行为未定义。`mutex` 让同一时间只有一个持锁者。避免持锁等待另一个恰好需要这把锁的线程，否则双方可能永远等下去，这叫死锁。

**原子变量**适合独立的取消标记。`shared_ptr<atomic<bool>>` 外层保证共享寿命，内层允许跨线程 `store(true)`、`load()`。取消是合作式的，各层需要主动检查。单个原子标记无法自动保护整组消息。

**条件变量**用于等待某个条件成立。在 [Agent::wait_for_idle](../../src/agent/agent.cpp) 搜索 `idle_cv_.wait`。`unique_lock` 可以暂时释放锁。等待时放锁并睡眠，收到通知后重新加锁检查 `!busy_`。即便发生偶然唤醒，也只有条件成立才能继续。生命周期结束时 `notify_all` 唤醒等待者。

线程启动后，`joinable()` 表示线程对象尚有关联的执行线程，即使工作已经做完也可能为真。`join()` 等它结束并回收关联。销毁仍可加入的 `std::thread` 会导致程序终止。退出界面时程序请求取消、清理工具子进程，尽早恢复终端，再等工作线程收尾。析构时也取消并等待模型列表线程，避免回调继续访问已经销毁的 `this`。

## 动手区分两个队列

界面队列把后台事件送到前台。回复过程中再提交一条消息，方向相反，走 [PendingMessageQueue](../../include/pi/agent/pending_queue.h)。保存下面的程序为 `build/lesson/queue.cpp`。

```cpp
#include <iostream>
#include <thread>
#include "pi/agent/pending_queue.h"

int main()
{
    pi::PendingMessageQueue queue;
    std::thread producer([&queue] {
        queue.enqueue(pi::Message::user("A"));
        queue.enqueue(pi::Message::user("B"));
    });
    producer.join();
    for (int i = 0; i < 3; ++i)
    {
        const auto batch = queue.drain();
        if (batch.empty()) std::cout << "empty\n";
        else std::cout << batch.front().text_content() << '\n';
    }
}
```

```bash
c++ -std=c++17 -pthread -Iinclude -Ithird_party/nlohmann_json build/lesson/queue.cpp -o build/lesson/queue
./build/lesson/queue
```

`-pthread` 启用平台的线程编译和链接支持。`join` 放在取消息之前让这次实验顺序确定。观察到 `A`、`B`、`empty` 各占一行。`drain` 一次只取一条，Agent 在轮次边界检查下一条。队列里的 `mutable std::mutex` 让只读查询 `has_items() const` 也能加锁。

**自测**　把 `join` 移到循环之后，三个输出可能全是 `empty` 吗？队列有锁为什么还会发生？

<details><summary>核对答案</summary>

可能。消费者可以在生产者入队前连查三次。互斥保证每次访问的一致性，执行顺序还要靠等待条件或明确的同步点来约束。

</details>

---

上一章 [为什么输入框能固定在底部](05-terminal.md)　·　下一章 [从网址到一条安全连接](07-sockets.md)
