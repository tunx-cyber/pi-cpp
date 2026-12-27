# 第 9 章　模型怎样调用工具

[教程首页](../TUTORIAL.md)

**目标**　手工复原 `read` 这次对话，分清模型给出的指令、程序执行的操作和下一轮提交的数据。

## 在两个请求之间暂停

运行首页的非交互实验。先猜一猜服务端有没有直接打开文件的必要，再打开 [lab.py](lab.py)，搜索 `do_POST`。服务端只看最后一条消息，按规则组装响应。`note.txt` 是启动时准备的练习数据。处理请求的代码没有调用打开文件的函数。

第一条 POST 最后一项的主要字段如下。程序实际还会携带模型名、系统提示和可用工具说明等信息。

```json
{"role":"user","content":"read"}
```

服务端返回一个调用请求。下面只摘取 `delta` 里的内容，省略外层选择数组。

```json
{
  "tool_calls": [{
    "index": 0,
    "id": "lesson-read",
    "type": "function",
    "function": {
      "name": "read",
      "arguments": "{\"path\":\"note.txt\"}"
    }
  }]
}
```

`index` 帮助把分片归到同一个调用，`id` 把调用与返回值对应起来。注意 `arguments` 外面有引号，里面的双引号前有反斜杠。外层 JSON 解析后它还是一段字符串。等各片段拼好，内层再解析成对象 `{"path":"note.txt"}`。

如果拼出的参数文本有问题，[parse_streaming_json](../../src/ai/json_util.cpp) 会尝试修复字符串中的控制字符和不合法转义，也会尝试可解析的前缀。仍然失败时返回空对象。对 `read` 来说，空对象缺少必填的 `path`，后面的参数校验会拦下它。

客户端解析完调用，在本机执行工具，把助手的调用和工具结果都追加到对话。第二条 POST 最后一项形如下面这样，省略文件内容末尾可能存在的换行。

```json
{"role":"tool","tool_call_id":"lesson-read","content":"local note"}
```

现在服务端可以从请求中读到结果，分两次回送 `"local "` 和 `"note"`。**文件读取发生在运行客户端的电脑上。** 换成真实端点，交回工具结果也意味着相应内容会随请求发给该端点。

## 一次任务为什么会有多轮

**状态机**用“当前处在哪一步，收到什么输入，接下来去哪一步”描述程序。读 [run_agent_loop 和 run_loop](../../src/agent/agent_loop.cpp) 时可以先画这张图。

```text
接收用户消息 → 开始一轮 → 取出待注入消息 → 请求助手
                  ↑                        ├─ 出错或取消 → 收尾
                  │                        ├─ 有工具调用 → 执行、追加结果 ┐
                  │                        └─ 只有文字 ────────────────┤
                  │                                                   ↓
                  └──── 还需把结果交给助手，或有排队消息 ─────── 轮次结束
                                                    无后续工作 → 任务结束
```

这里的“一轮”指一次助手请求及其工具处理。一条用户输入可能产生多轮。`read` 示例有 1 次任务、2 个助手轮次、1 次工具调用。`AgentStart/AgentEnd` 包住整次任务，`TurnStart/TurnEnd` 包住一轮。用户、助手和工具消息有各自的开始和结束事件。流式的 `MessageUpdate` 会多次出现。

沿源码向下读，每次只回答一个问题。

| 入口 | 要找的答案 |
|---|---|
| [AgentSession::prompt](../../src/app/agent_session.cpp) | 怎样把用户文字和可选图片装入一条消息 |
| [AgentHarness](../../src/harness/agent_harness.cpp) | 谁负责把会话、Agent 和订阅者接在一起 |
| [Agent::prompt_messages](../../src/agent/agent.cpp) | 谁维护忙闲状态，怎样取得历史和工具快照 |
| [agent_loop.cpp](../../src/agent/agent_loop.cpp) | 哪些事件触发消息更新，何时决定继续一轮 |
| [tool_executor.cpp](../../src/agent/tool_executor.cpp) | 谁把工具名变成具体函数，如何保留调用顺序 |

工具通常需要下一轮处理结果。实现还考虑了整批结果的 `terminate` 标志、回调 `shouldStopAfterTurn` 和等待注入的新消息。输入排队走 `steer`，它让下一轮有新消息可用。已经发出的 HTTP 正文不会因为之后敲了几个字而改变。

## 怎样把 C++ 函数交给 Agent

在 [coding_tools.cpp](../../src/tools/coding_tools.cpp) 找到 `make_read_tool`，再打开 [file_tools.cpp](../../src/tools/file_tools.cpp)。每个 [AgentTool](../../include/pi/agent/types.h) 把几个部分放在一起。

- `name`、`description` 让模型知道工具叫什么、做什么。
- `parameters` 用 JSON Schema 描述参数的结构。例如 `read` 需要字符串 `path`，可以额外给整数 `maxLines`。
- `execute` 是本地回调，接收调用 ID、解析后的参数和共享取消标记。函数代码留在客户端。线上发送的是工具定义和数据。
- `executionMode` 规定能否与这批里的其他工具并行。默认值为 `Parallel`。

[make_text_tool](../../include/pi/tools/text_tool.h) 用函数模板接收不同 Lambda，`[execute = std::move(execute)]` 把执行函数移入新的闭包。`result.content.emplace_back()` 直接在容器尾部构造内容块，返回新元素的引用。`auto& block` 给它起名，填入文本后就能统一返回 `ToolResult`。

## 工具执行前后要检查什么

[参数校验器](../../src/agent/json_schema.cpp) 支持类型、枚举、必填字段、对象属性和数组元素等规则。对属性和元素重复调用同一个校验函数，这种处理嵌套结构的方式叫递归。校验通过只能说明数据满足已检查的规则。路径能否访问、文件是否存在仍由具体工具判断。

| `read` 的参数 | 最先遇到的结果 |
|---|---|
| `{}` | 缺少必填的 `path` |
| `{"path":12}` | 类型不匹配 |
| `{"path":"missing.txt"}` | 结构合法，文件工具再报告文件问题 |
| `{"path":"note.txt","maxLines":1}` | 在实验目录中读到第一行 |

执行器会把未知工具、校验失败、抛出的异常转换成错误结果。也有工具直接返回以 `Error` 开头的文本。调试时分别检查执行器的 `isError` 和结果正文，不能只看其中之一。

## 并行完成和有序返回

假设助手依次请求 A、B、C 三次独立读取，实际完成顺序是 B、C、A。若任一匹配的工具要求 `Sequential`，整批走顺序执行。走并行分支时可按下列过程跟踪。

1. 按调用顺序准备条目并发出开始事件，预先分配结果数组。`reserve` 只预留容量，`vector<T>(n)` 才直接创建 n 个元素。
2. 最多 8 个工作线程用 `next.fetch_add(1)` 原子地领取下标。每个线程只写对应的结果槽，完成顺序在锁内追加。
3. 通过 `ScopeExit` 等待线程结束。工作线程若遇到未预期异常，用 `exception_ptr` 保存，再由调用线程重新抛出。异常不会自动沿着创建线程的函数调用栈返回。
4. 调用线程按 B、C、A 发出结束事件，再按 A、B、C 组装给模型的结果消息。顺序稳定并不保证两个同时修改同一文件的操作互不干扰。

## 再看三种工具

- [web_fetch](../../src/tools/web_tools.cpp) 用 HTTP 客户端获取页面，可请求压缩，限制响应大小、时间和重定向次数。跨来源比较协议、主机和有效端口，允许跨来源的跳转时会停止转发原有自定义头，HTTPS 降级受限。
- [web_search](../../src/tools/web_tools.cpp) 另行请求搜索服务，在服务端完成检索。[配置加载](../../src/app/settings.cpp) 优先使用搜索专用密钥，同源时才允许回退到对话密钥。搜索结果和网页内容都应当作为外部数据看待。
- [subagent](../../src/agent/subagent_tool.cpp) 在父工具执行路径中创建另一份 Agent 和独立对话，按需读取父级当前模型与思考设置，把最终文本作为工具结果带回。它要求顺序执行，默认最多 20 轮、嵌套深度 2，父级取消会向下传递。创建子 Agent 本身不会执行一次 `fork`。

**自测**　服务端已经发来 `tool_calls` 字段，参数只收到 `{"pa`。这时能开始读文件吗？为什么需要 `tool_call_id`？

<details><summary>核对答案</summary>

等对应参数拼完整并解析、校验后才能执行。一次响应里可能有多个同名调用，`tool_call_id` 让服务端知道每份结果对应哪一次调用。可以在 [流式工具测试](../../tests/ai/transport_test.cpp) 搜索 `StreamsToolCallsWithDeltaAccumulation`。

</details>

---

上一章 [从 HTTP 字节到屏幕上的字](08-streaming.md)　·　下一章 [文件、管道与子进程](10-processes.md)
