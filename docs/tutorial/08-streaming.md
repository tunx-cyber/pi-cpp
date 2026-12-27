# 第 8 章　从 HTTP 字节到屏幕上的字

[教程首页](../TUTORIAL.md)

**目标**　能分清 TCP 字节、HTTP 正文、SSE 事件、JSON 字段和 UI 增量。最后把“你”从第一个字节后切开，用仓库里的解析器恢复整条消息。

## 一条请求长什么样

[openai_request.cpp](../../src/ai/openai_request.cpp) 把内部消息转换为服务端约定的格式。[openai_mini.cpp](../../src/ai/openai_mini.cpp) 序列化正文，补齐路径和请求头，交给 [HTTP 客户端](../../src/net/http_client.cpp)。下面是一条简化请求，省略了真实的系统提示和工具说明，用假密钥。最后一行正文后不计换行。

```http
POST /v1/chat/completions HTTP/1.1
Host: 127.0.0.1:8000
Connection: close
Authorization: Bearer local-only
Content-Type: application/json
Content-Length: 81

{"model":"classroom","stream":true,"messages":[{"role":"user","content":"read"}]}
```

第一行由方法、目标路径、协议版本组成。`GET` 通常读取资源，`POST` 在此提交对话数据。`Host` 指定目标主机和端口，`Authorization` 放凭证，`Content-Type` 说明正文类型。HTTP/1.1 头部每行以回车换行 `\r\n` 结束，空行把头部和正文分开。

`Content-Length` 只计正文的字节。复制同一行 JSON 用下面的命令数一次。`printf` 不额外加换行，`wc -c` 数字节。再把 `read` 换成 `你好`，结果从 81 变成 83。

```bash
printf '%s' '{"model":"classroom","stream":true,"messages":[{"role":"user","content":"read"}]}' | wc -c
```

**JSON** 是一种文本数据表示。花括号表示按名字查字段的对象，方括号表示有顺序的数组，双引号包住字符串。还可表示数值、`true`、`false` 和 `null`。C++ 中 `using Json = nlohmann::json` 给库类型取短名。`dump()` 生成文本，`Json::parse` 从文本读回值。对网络输入先用 `contains`、`is_array`、`is_string` 等判断，再访问并提取具体类型。

请求还会按模型能力转换。`transform_messages` 处理历史里缺少的工具结果和不支持的图片，`convert_messages` 处理角色及工具调用 ID，模型配置决定思考参数怎样映射。程序内部的 `Role::ToolResult` 在这里变成线上字段 `"role":"tool"`。

## 响应什么时候读完

看返回的第一行，例如 `HTTP/1.1 200 OK`。200 表示 HTTP 请求成功。常见 400 提示检查请求格式，401 提示检查凭证，404 提示检查路径，429 提示请求受限，5xx 指向服务端故障。流式服务即使先给了 200，后面仍可能发一个错误对象。

有正文时，[Reader::read_body](../../src/net/http_client.cpp) 按边界读取。

| 服务端如何标记 | 客户端如何读 | 例子 |
|---|---|---|
| `Content-Length: 6` | 读满 6 字节，提前断开会出错 | 正文 `你好` |
| `Transfer-Encoding: chunked` | 每块先读十六进制长度，再读数据和行尾。零长度块后读完尾部字段 | `3\r\n你\r\n3\r\n好\r\n0\r\n\r\n` |
| 两者都没有，且该响应允许正文 | 一直读到对端关闭发送方向 | 以连接结束为边界 |

`HEAD` 以及某些状态码跳过正文。这里若同时读到分块和长度头，会因边界歧义报错。响应头有大小限制，避免无限增长。`std::from_chars` 把一段字符转换成数字，检查错误码和停下的位置，可以拒绝溢出和夹杂其他字符的长度。

`on_response` 在最终响应头读完时回调。随后客户端去掉分块编码，按需解压，再交给 `on_chunk`。开启 zlib 时 `web_fetch` 可以接受 gzip 和 deflate。普通请求能保留整份正文，[HttpRequest](../../include/pi/net/http_client.h) 默认对收集的正文设 16 MiB 上限。流式聊天把 `collect_body` 设为 `false`，成功时直接处理片段。HTTP 错误正文会保留用于报告错误。这个上限针对收集的正文，不能用它推断整个进程的内存上限。

## SSE 怎样从字节中切出事件

SSE（Server-Sent Events，服务端发送事件）允许服务器在一个响应里连续发文本事件，常见响应类型是 `text/event-stream`。下方只画正文。认真看每条 `data` 后面的空行。

```text
data: {"choices":[{"index":0,"delta":{"content":"你"},"finish_reason":null}]}

data: {"choices":[{"index":0,"delta":{"content":"好"},"finish_reason":"stop"}]}

data: [DONE]

```

每次网络读取都可能在任意位置结束。HTTP 的一块可以含半个事件或多个事件，SSE 的一次事件也可能包含多行。[SseParser](../../src/ai/sse_parser.cpp) 内部保留未完成的字节和当前事件。

1. `feed(data, size)` 把字节追加进 `buffer_`，只处理已读到换行的完整行，去掉行末可能存在的回车。
2. 以冒号开头的注释行跳过。字段可包含 `event`、`id`、`data`。连续多个 `data` 的值用换行连接。
3. 空行触发一次派发，清空当前事件状态，余下的部分继续等下次输入。流结束时本项目的 `finalize()` 会尝试交出末尾没有空行的事件。
4. 上层再解释 `data` 是 JSON 还是 `[DONE]`。解析器本身无须知道模型协议。

### 动手把字节拆开

保存为 `build/lesson/sse.cpp`。刻意让第一段只含“你”的第一个字节，最后还加一个没有换行的事件。

```cpp
#include <iostream>
#include <string>
#include "pi/ai/sse_parser.h"

int main()
{
    pi::SseParser parser;
    const std::string wire = "data: 你\r\ndata: 好\r\n\r\ndata: [DONE]";
    const auto cut = wire.find("你") + 1;
    const auto first = parser.feed(wire.substr(0, cut));
    std::cout << "first=" << first.size() << '\n';
    const auto second = parser.feed(wire.substr(cut));
    std::cout << "second=" << second.size() << '\n';
    for (const auto& event : second) std::cout << event.data << '\n';
    for (const auto& event : parser.finalize()) std::cout << event.data << '\n';
}
```

```bash
c++ -std=c++17 -Iinclude src/ai/sse_parser.cpp build/lesson/sse.cpp -o build/lesson/sse
./build/lesson/sse
```

```text
first=0
second=1
你
好
[DONE]
```

第二次得到一个事件，其中有两行内容。最后一行由 `finalize()` 交出。与第 2 章不同，这次编译命令还带上函数定义所在的 `src/ai/sse_parser.cpp`。试着省掉它，观察第 1 章提到的链接错误。

## 事件怎样变成一个可见的字

在 [handle_sse_event](../../src/ai/openai_transport.cpp) 搜索 `choices`。程序读取第一个选择，提取 `delta.content` 的新增文字，生成 `TextDelta`，再经过 `MessageUpdate → UiEvent::Delta → print_delta`。思考片段和工具调用参数也有各自的事件类型。

如果第 1 次复制 1 字节，第 2 次复制累计的 2 字节，直到第 n 次复制 n 字节，总量为 `n(n+1)/2`。因此增量事件只带新增部分，在块边界和结束时才需要完整快照。工具调用的参数也先拼接，到块结束时再解析。

| 终止信号 | 所在层与含义 |
|---|---|
| `finish_reason: "stop"` 或 `"length"` | 模型本次正常停止或达到长度限制 |
| `finish_reason: "tool_calls"` | 要求调用工具，本次模型响应结束，整次用户任务可能还要继续 |
| `data: [DONE]` | 服务约定的流尾标记，项目把它视为收到结束信号并停止派发后续 SSE |
| TCP EOF | 对端的字节到头了。若既无有效结束原因也无上述标记，传输层会报告流不完整 |

`[DONE]`、HTTP 正文边界和进程退出是三个时刻。本项目即使停止派发 SSE，底层请求仍按 HTTP 边界完成读取。

## 超时和重试

聊天 [StreamRequestOptions](../../include/pi/ai/transport_adapter.h) 默认总超时为 600000 毫秒，默认额外重试次数为 0。查询模型列表有独立的较短超时。启用重试时，轻量客户端对传输异常、429 和 5xx 等情况按次数延迟重试。POST 可能已被处理，甚至已有一部分输出到达界面。诊断慢请求时先看尝试次数、已收到的数据和服务端状态，不能假设重复提交没有代价。

**自测**　服务一次写出两条 SSE，客户端就一定调用两次 `recv` 吗？一次 `TextDelta` 就是一个模型 token 吗？

<details><summary>核对答案</summary>

都不能这样计数。TCP 读取次数由缓冲及调度等决定。token 是模型分词器处理的单位，服务可以把多个 token 合在一个增量里。可以把练习改成每次喂 1 字节，派发完成的内容仍应一样。

</details>

---

上一章 [从网址到一条安全连接](07-sockets.md)　·　下一章 [模型怎样调用工具](09-agent.md)
