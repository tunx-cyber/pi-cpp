# pi-cpp 技术文档

第一次读这个项目，可以先跟着 [入门教程](TUTORIAL.md) 在本机跑通一次对话，再用 [源码索引](tutorial/reference.md) 查找各模块的入口。

pi（TypeScript 终端 Agent）的 C++17 移植版。本文档描述代码实现的技术细节：架构、各模块设计、并发模型、wire 协议、会话格式、与 pi 的映射关系及测试策略。

## 1. 总体架构

模型请求沿以下调用链执行。`web_fetch` 与 `web_search` 也直接复用 `net`。

```
app(REPL)  →  harness  →  agent  →  ai  →  net
```

```
pi-cpp/
├── include/pi/
│   ├── net/      POSIX socket、OpenSSL、HTTP/1.1 和回调接口
│   ├── ai/       类型、事件、模型表、/models 列表、SSE 解析、TransportAdapter 接口、openai 轻量客户端传输
│   ├── agent/    Agent 状态机、对话循环、工具批次执行、schema 校验和子 Agent
│   ├── harness/  会话(JSONL)、压缩、skills、模板、env(POSIX)、AgentHarness
│   ├── tools/    工具注册、工作区、文件操作、Shell 和联网工具
│   ├── app/      settings、图片、slash 命令、REPL、AgentSession
│   └── util/     Result、UniqueFd、ScopeExit
├── src/          按层组织的实现（只放 .cpp，头文件一律进 include/）
├── apps/repl/main.cpp  薄入口（交互 REPL / 管道一次性对话）
└── tests/        googletest 单测 + test_utils（本地 HTTP 服务器、脚本化 transport）
```

### 构建目标

| 目标 | 源码 | 直接依赖 |
|---|---|---|
| `pi_net` | `src/net/` | Threads、OpenSSL，可选 zlib |
| `pi_core` | `src/ai/`、`src/agent/`、`src/harness/` | `pi_net`、Threads、nlohmann/json |
| `pi_tools` | `src/tools/` | `pi_core` |
| `pi_app` | `src/app/` | `pi_core`、`pi_tools`，私有头文件依赖 stb |
| `picpp` | `apps/repl/main.cpp` | `pi_app` |
| `pi_tests` | `tests/` 下的 C++ 用例 | `pi_app`、`gtest_main` |

每个实现文件只在所属目标编译一次。`pi_build_options` 为各目标统一设置警告与 Sanitizer 选项。`pi_net` 不依赖 JSON 库，`pi_core` 通过 `AgentTool` 执行回调，无需依赖具体工具。

### 核心设计约束

1. **`TransportAdapter` 向 agent 提供模型事件**。默认适配器通过轻量 OpenAI 客户端处理请求和 SSE，底层 HTTP 交给 `pi::net`。
2. **事件是普通 struct + `std::function` sink**。`stream_chat` 同步阻塞地驱动事件流，上层通过 sink 消费。
3. **`stream_chat`** 正常完成时发出 `Done`（`stopReason=stop/length/toolUse`）。请求失败或取消时发出 `Error`，并通过 `stopReason` 和 `errorMessage` 报告原因。
4. **调用方同步等待结果**。工具批次最多使用 8 个工作线程，子 agent 在父工具线程内联运行。UI 事件泵和主机名解析使用独立线程。

## 2. ai 层

### 2.1 公共类型（types.h）

- `Json = nlohmann::json`——单点别名，替换 JSON 库只改一处。
- `ContentBlock`：text / thinking（含 `thinkingSignature`）/ image（base64 + mime）/ toolCall（id/name/arguments/thoughtSignature）。
- `Message`：role + content 块 + assistant 字段（api/provider/model/responseId/usage/stopReason/errorMessage）+ toolResult 字段（toolCallId/toolName/isError/details）。
- `Usage`：input/output/cacheRead/cacheWrite/totalTokens（只记录 token 数量，不含金额）。
- `ModelInfo` 描述模型标识、端点、输入类型、推理级别映射和 token 上限。
- `StreamEvent` 包括流开始、文本/思考/工具调用各自的开始、增量和结束事件，以及终止事件 `Done` 和 `Error`。块边界携带消息快照，增量只传新增内容，终止事件携带最终消息。

### 2.2 模型表与远端列表（model_registry.h）

- 只读表保存 `deepseek-v4-flash` 与 `deepseek-v4-pro` 的元数据。两者都支持思考，上下文窗口为 1M，最大输出为 384k。
- `list_remote_models` 调用 `GET {baseUrl}/models`，由 `parse_model_list_response` 按服务端顺序保留每个有效 id 的第一条记录。`AgentSession::select_model_from_list` 负责从列表选择模型，供单次调用和交互模式共用。
- `resolve_model_info(id, baseUrl)` 优先返回精确匹配的内置模型。远端模型保留原 id 和端点，通过 `find_model_template` 按 provider 前缀、端点 host 依次推断能力。同族候选中优先选择 id 公共前缀最长的模型。
- 无法匹配时，新选的模型使用通用配置，支持文本和图片，默认关闭推理，上下文窗口为 131072，最大输出为 32768。`AgentHarness::reload` 恢复历史会话时沿用构造时的默认模型配置。
- **不做 thinking 能力校验**：不再根据模型元数据过滤/回退级别（`get_supported_thinking_levels`/`clamp_thinking_level` 已删除）。`thinkingLevelMap` 只用于 wire 映射（如 high→"high"、xhigh→"max"，无映射时原样发送级别名）；模型是否支持由真实请求决定，错误直接显示给用户并提示可用 `/thinking` 调整。

### 2.3 SSE 与容错 JSON（sse_parser / json_util）

- `SseParser` 增量解析 SSE，支持 CRLF、多行 data 和末尾没有空行的帧。`openai::ServerSentEvent` 是 `pi::SseEvent` 的别名，回调直接读取 `event`、`id`、`data` 和 `rawLines`。回调返回 false 后停止分发，包括同一数据块中的剩余帧。
- `repair_json`：修复字符串内的控制字符与非法转义（镜像 `repairJson`）。
- `parse_streaming_json`：完整解析 → repair 重试 → 前缀扫描回退（`longest_valid_json_prefix`：一次前向扫描收集「可能成为完整 JSON 值末尾」的位置，从右向左尝试解析；避免逐字符弹出重解析对未闭合大字符串（write 工具的流式参数）的 O(n²) 最坏情况）→ `{}` 兜底。永不抛异常。

### 2.4 TransportAdapter 接口（transport_adapter.h）

`transport_adapter.h` 同时声明默认实现 `OpenAiCompletionsTransport` 和工厂 `make_openai_completions_transport`。每次调用单独创建 HTTP 客户端和流状态，同一适配器的请求仍串行执行。

```cpp
using StreamEventSink = std::function<void(const StreamEvent&)>;

struct StreamRequestOptions {
  std::optional<std::string> apiKey;
  std::optional<ThinkingLevel> reasoning;
  std::optional<int> maxTokens;
  std::optional<double> temperature;
  std::map<std::string, std::string> headers;
  std::shared_ptr<std::atomic<bool>> abort;  // 中断标志，贯穿 transport 与工具
  int maxRetries;
  std::chrono::milliseconds timeoutMs;
  std::string systemPrompt;
  std::vector<Tool> tools;
  std::function<void(int, const std::map<std::string,std::string>&)> onResponse;
};

class TransportAdapter {
 public:
  virtual void stream_chat(const ModelInfo&, const std::vector<Message>&,
                           const StreamRequestOptions&, const StreamEventSink& sink) = 0;
  Message complete_chat(...);  // 聚合版本：收集至 done/error
};
```

### 2.5 OpenAI Chat Completions 传输（openai_request.cpp / openai_transport.cpp）

`openai_request.cpp` 中的 `build_openai_chat_request` 组装一次请求所需的消息、工具和参数。

1. `convert_messages` 直接遍历历史，跳过错误或中止的助手消息。非视觉模型用占位文本替代图片，合并相邻的图片占位符。每个工具结果生成独立的 tool 消息，缺少结果的工具调用补上 `No result provided`，同组图片放在紧随其后的一条 user 消息中。
2. `convert_assistant` 拼接文本和思考内容，按原签名回放推理字段，并序列化工具参数。跨模型回放时跳过隐藏的思考内容，将可见的思考内容转成文本。
3. 对支持推理的 DeepSeek 模型，适配器添加顶层 `thinking` 字段并补齐助手消息的 `reasoning_content`。`thinkingLevelMap` 决定 `reasoning_effort` 的取值。
4. `openai_mini.cpp` 中的 `build_chat_request_body` 把临时请求的文本、图片和额外字段移入 JSON，序列化后立即释放 JSON 树，单文本块且无工具调用时发送字符串，纯工具调用的助手消息发送 `content: null`。客户端统一添加鉴权头，重试时复用同一请求体。

`openai_transport.cpp` 中的 `handle_sse_event` 将每个 SSE 帧转换为零个或多个流式事件。

- `responseId ||= chunk.id`、`responseModel ||= chunk.model`（与请求模型不同时）；
- `chunk.usage` → `parse_chunk_usage`：`input = max(0, prompt - cacheRead - cacheWrite)`、`totalTokens = 四项和`；兼容 `choice.usage` 兜底；
- `finish_reason` → `map_stop_reason`：stop/end→stop、length→length、function_call/tool_calls→toolUse、content_filter/network_error/未知→error（带 "Provider finish_reason: ..." 描述）；
- delta.content → text 块；`reasoning_content/reasoning/reasoning_text`（取第一个非空字段）→ thinking 块，signature=字段名；
- delta.tool_calls 按 index/id 累积（`byStreamIndex`/`byCallId` 双索引），`partialArgs` 累积 + `parse_streaming_json` 容错解析；
- `reasoning_details` → 匹配 toolCall 的 `thoughtSignature`；
- 每个 chunk 间检查 abort → 返回 false 停止分发 + HttpClient 中止连接；
- 无法解析的 chunk 计入 `malformedChunks`，流无 finish_reason 终止时并入最终错误信息（便于排查损坏流）；
- 流结束后按 block 顺序发 end 事件（thinking_end → toolcall_end → text_end），再检查 abort/error/无 finish_reason 三种后置条件，发 done。

### 2.6 共享网络层（pi/net）

`net::make_http_client(signal)` 返回同步的 `HttpClient`。每次请求使用独立连接。模型列表、流式对话、`web_fetch`、`web_search` 都走同一实现，单测可以注入自己的 `HttpClient`。OpenAI 客户端继续暴露原有 HTTP 类型的别名。

- `socket.cpp` 通过非阻塞 POSIX socket 和 `poll` 处理 IPv4、IPv6、部分读写和中断。连接阶段默认限时 10 秒，包含 DNS、代理 CONNECT 和 TLS 握手。总时限覆盖所有重定向。等待期间每隔至多 50 ms 检查一次取消标志。系统 `getaddrinfo` 无法立即取消，调用方可提前返回，后台查询仅持有参数副本，最多允许 16 个同时解析。
- HTTPS 使用 OpenSSL，最低 TLS 1.2。域名设置 SNI 并校验主机名，IP 字面量按证书中的 IP 校验。信任根使用 OpenSSL 默认路径。通过 HTTP 代理时，客户端在隧道内完成 TLS 校验后才发送鉴权头。
- `http_client.cpp` 支持 GET、HEAD 和 POST。解析器跳过临时响应，按 Content-Length、chunked 或连接关闭读取正文。每行最多 8 KiB，每组响应头最多 64 KiB。冲突的长度字段、非法分块和截断的定长或分块响应都会导致请求失败。
- 在处理最终响应的正文前，`onResponse` 收到状态码和名称已转小写的响应头。成功的流式对话通过 `on_chunk` 增量交给 `SseParser`。即使 `collect_body=false`，HTTP 4xx/5xx 仍保留错误正文供 `openai::extract_error_message` 解析。默认缓冲上限为 16 MiB，`web_search` 上限为 5 MiB，`web_fetch` 按 `max_chars` 的四倍限制解压后字节数。
- 模型请求最多跟随 5 次同源跳转。`web_fetch` 可跨来源跳转，跨来源时仅转发调用方的 Accept 和 User-Agent。`web_search` 禁用跳转。客户端拒绝 HTTPS 降级和跨来源转发 POST 正文。

## 3. agent 层

### 3.1 steering 注入（pending_queue.h）

`PendingMessageQueue`：每次 drain 取一条（one-at-a-time），mutex 保护。注入时机：

- 首个 LLM 调用前（`getSteeringMessages` 初始轮询）；
- 每个工具批次后（turn_end 之后的 steering 轮询）。

### 3.2 agent 循环（agent_loop.cpp）

事件序列（对照 `agent-loop.ts`）：

```
agent_start
turn_start
[per prompt] message_start / message_end
inner loop:
  (pending steering 注入: message_start/end)
  stream_assistant_response → message_start → message_update×N → message_end
  error/aborted → turn_end + agent_end（提前终止）
  toolCalls → 工具批次 → toolResult 消息(message_start/end)
  turn_end(message)
  shouldStopAfterTurn → agent_end（提前退出）
  pendingMessages = getSteeringMessages()
inner loop: 每轮结束 drain steering，非空则继续；否则 agent_end
```

`stream_assistant_response` 状态机：Start 事件把 partial message 推入 context（`addedPartial=true`），中间事件替换 `context.messages.back()`，Done/Error 用最终消息收尾；未收到终止事件时防御性补发 message_end。

### 3.3 工具批次（tool_executor.cpp）

`agent_loop.cpp` 从模型消息提取调用列表，交给 `execute_tool_calls`。执行器只接收工具列表、调用列表、事件回调和取消信号。

- `prepare_tool_call` 在对话线程发出开始事件，按名称查找工具并校验 JSON Schema。`execute_prepared` 检查取消信号，再调用工具。参数错误、未知工具和执行异常会转换成带 `isError` 的工具结果。
- 默认并行模式最多创建 8 个工作线程，通过原子索引分配任务。对话线程等待所有工作线程结束，按完成顺序派发 `ToolExecutionEnd`，按调用顺序生成结果消息。
- 批次中有一个工具声明 `Sequential` 时，整批按顺序执行。每个调用完成后立即派发结果消息并检查取消信号。子 Agent 使用此模式。
- 仅当非空批次中每个结果都设置 `terminate` 时，执行器才要求循环停止。

### 3.4 Agent 状态机（agent.cpp）

- `message_snapshot()` 返回只读消息快照，普通请求、上下文统计和会话回放共享这份历史。模型请求在 `stream_chat` 返回后释放快照，随后 `MessageEnd` 追加消息。如果仍有读者持有旧快照，追加前先复制。配置了 `shouldStopAfterTurn` 时保留完整的独立上下文供钩子读取。
- `prompt` 同步阻塞执行（调用线程 = run 线程），busy 时抛 `std::runtime_error`（镜像 TS 的 activeRun 检查）；
- `abort()` 设置共享 `std::atomic<bool>`，贯穿 transport（HttpClient 中止连接）与工具（execute 收到同一 signal）；
- 事件只在 run 线程派发；listeners 按订阅顺序同步调用，`subscribe` 返回的取消函数通过 alive 标志生效。

### 3.5 子 agent（subagent_tool.cpp）

REPL 每次调用子 agent 时在同一把锁下读取当前模型和思考等级。切换模型或恢复会话后无需重新加载工具。调用方可在 `SubagentToolOptions` 中显式指定其中一项或两项。

- 工具 `execute` 在**父工具线程上内联**运行子 Agent（不跳线程）；
- 子 agent 工具列表 = 共享工具 + 递归 `subagent` 工具（depth+1）；
- abort 链：父 signal → 专用 watcher 线程（`run_finished` 标志防无限轮询）→ `sub_agent.abort()`；prompt 前已 abort 直接失败；
- 防护：`maxNestingDepth`（depth 超限返回错误）、`maxTurns`（`shouldStopAfterTurn` 钩子计数，达到即停；若最后一轮已给出干净的最终回答则照常返回，仅当最后一条 assistant 消息仍含工具调用——工作被截断——时才报超限）；
- 结果包装为 `<subagent>\n{最终 assistant 文本}\n</subagent>`（排除 error/aborted 消息）。

## 4. harness 层

### 4.1 会话存储与编解码

`session_types.h` 描述会话条目、元数据、上下文和错误。`session_codec.cpp` 负责消息和条目的 JSON 转换，条目字段错误会标明文件和行号。`session.cpp` 负责文件头、追加、尾行修复和上下文重放。`jsonl_repo.cpp` 负责会话的创建、查找和列表。

JSONL 格式（pi 兼容 version-3）：

```
{"type":"session","version":3,"id":"...","timestamp":"ISO8601","cwd":"..."}   ← 头部
{"type":"message","id":"8位","parentId":null,"timestamp":"...","message":{role,content[],usage,stopReason,...}}
{"type":"thinking_level_change","thinkingLevel":"high"}
{"type":"model_change","provider":"deepseek","modelId":"deepseek-v4-flash"}
{"type":"active_tools_change","activeToolNames":[...]}
{"type":"compaction","summary":"...","firstKeptEntryId":"...","tokensBefore":123,"details":{...},"fromHook":false}
```

- `message.usage` 只写 input/output/cacheRead/cacheWrite/totalTokens：单价无法确定，不再写入 cost；读取旧文件时忽略其中的 cost 字段（向后兼容）。

- `JsonlSessionStorage`：append-only；`current_leaf_id_` 始终指向最后一条（线性历史）；`get_path_to_root` 沿 parentId 回溯（父链不存在报 invalid_session）；条目 id 为 uuidv7 前 8 位（冲突重试，uuidv7 内部状态串行化）。
- **线程安全**：所有公开方法由内部 mutex 保护；`append_child` 在单次加锁内完成「生成 id → 挂到当前 leaf → 落盘」。run 线程（消息持久化）与 UI 线程（/model、/thinking、/tools 切换）并发追加时历史链保持线性，不会交错写坏 JSONL。
- `/resume` 按文件头选择会话，`open()` 逐行解析选中的 JSONL 并建立索引。只有最后一条非空记录的 JSON 解析失败时才会尝试修复，按字节截去损坏尾行并保留之前的换行格式。中间记录损坏时返回错误，原文件保持不变。
- 目录布局：`~/.pi-cpp/agent/sessions/<--编码后cwd-->/<ts>_<id>.jsonl`，cwd 编码为 `--` + 路径去前导 `/`、`/:\` 换 `-` + `--`。
- `/sessions` 用 `FileSystem::for_each_line` 流式扫描：只解析 header 与首个用户消息，消息条数按顶层 `type` 字段计数（不把整份会话/图片 base64 读进内存）。
- 会话是**线性历史**：条目类型只有 message / thinking_level_change / model_change / active_tools_change / compaction；不再支持 pi 的 branch/fork/label/custom_session_info 条目（`parentId` 仍写入，便于校验链式完整）。
- `Session::build_context` 按当前叶子的父链收集条目下标，正序恢复模型、思考等级和工具配置。只复制当前分支上需要的消息。若有压缩记录，先输出最新摘要，再从 `firstKeptEntryId` 开始保留消息。

### 4.2 压缩

`compaction.cpp` 估算 token、选择保留边界并收集文件操作。`compaction_summary.cpp` 格式化对话、调用模型并组装摘要与文件列表。

- `estimate_tokens` 累加文本、思考内容、工具名和参数 JSON 的 UTF-8 字节数，每条消息除以 4 并向上取整，每张图片另加 1200 tokens。`estimate_context_tokens` 从最新消息向前估算，遇到成功助手消息的非零用量就把它加到估算值中并停止。未返回用量或全为零时逐条估算。
- 只保留**手动** `/compact`：不再有自动压缩判定与 `compaction.enabled` 配置（旧文件中的 `enabled` 键被忽略）；`reserveTokens`（默认 16384）与 `keepRecentTokens`（默认 20000）只影响切点；
- `find_cut_point`：从尾部累积到 `keepRecentTokens`，切点取合法边界（user/assistant 消息）；切点前若是 toolResult 等非边界则前移；切点非 user 消息时检测 split-turn（回溯最近的 user 起始）；
- `prepare_compaction`：跳过上次压缩后的边界、继承上次的 `readFiles/modifiedFiles` details、提取历史中的 read/write/edit 工具参数（路径）；无可摘要消息（如新会话只有 model_change 等条目）时返回空 preparation，调用方报 "Nothing to compact" 而不是对空对话发起 LLM 调用；
- `compact`：LLM 生成摘要（`SUMMARIZATION_SYSTEM_PROMPT` + 结构化格式，带 `<previous-summary>` 增量更新），split-turn 时附加 turn-prefix 摘要；追加 `<read-files>/<modified-files>` 标签；
- `AgentHarness::compact`（仅 `/compact` 调用）：prepare → generate → `session.append_compaction` → 用 `build_context` 重放结果替换 agent 消息。REPL 把它放到 worker 线程执行，UI 不冻结；`abort()` 同时设置压缩的中止信号，Esc 可取消。

### 4.3 skills / 模板

- `load_skills`：递归遍历目录，优先 `SKILL.md`，根目录 `.md` 也加载；frontmatter 简化 YAML 解析（`key: value`、引号、`disable-model-invocation: true`）；name 校验（小写 a-z/0-9/连字符、与父目录名一致、≤64）；无 description 的 skill 丢弃并产生诊断。
- `format_skills_for_system_prompt`：`<available_skills>` XML（name/description/location，XML 转义）。
- `parse_command_args`：shell 风格引号解析；`substitute_args`：`$1`/`$@`/`$ARGUMENTS`/`${@:N}`/`${@:N:L}`（越界为空）。

### 4.4 env（POSIX）

- `PosixFileSystem` 使用 `Result<T, FileError>` 返回结果。`resolve` 相对工作目录解析路径，`absolute_path` 进行语法归一化，`for_each_line` 支持提前停止逐行读取。
- `PosixShell::exec`：fork/exec `/bin/sh -c`，stdout/stderr 管道**非阻塞 + poll(100ms)**，abort → SIGKILL，timeout 秒级；流式回调 `onStdout/onStderr`；`options.env` 覆盖在 fork 前构造 envp（fork 后至 exec 之间只允许 async-signal-safe 调用，不能在子进程 setenv/malloc），经 `execle` 传入。

### 4.5 AgentHarness

- 构造：Agent + Session + 工具 + skills + transport；订阅 agent 事件 → `message_end` 持久化（用量随消息落盘）。
- `resume`：`build_context` 恢复 model/thinking/active tools/messages。模型 id 在注册表里查不到（运行时从 `/models` 选择）时，沿用默认模型结构还原该 id，不再静默退回默认模型。
- `set_model`/`set_thinking_level`/`set_tools`：持久化 `model_change`/`thinking_level_change`/`active_tools_change` 条目。
- 压缩：不再自动触发；只有用户执行 `/compact` 时才 prepare→summarize→append。

## 5. app 层

### 5.1 settings（只读环境变量）

`Settings::load` 按变量读取进程环境、项目和用户的 `.env`。旧版 `~/.pi-cpp/settings.json` 会被忽略。

| 变量 | 字段 | 说明 |
|---|---|---|
| `PI_API_KEY` | `apiKey` | 最高优先级 |
| `OPENAI_API_KEY` | `apiKey` | 回退 |
| `PI_BASE_URL` | `baseUrl` | 默认 `https://api.deepseek.com`；规范化见下 |
| `DEEPSEEK_SEARCH_BASE_URL` | `webSearch.baseUrl` | 默认 `https://api.deepseek.com/anthropic/v1`，请求时追加 `/messages` |
| `DEEPSEEK_SEARCH_API_KEY` | `webSearch.apiKey` | 仅在同源时允许回退到对话密钥 |
| `PI_MODEL` | `model` | 空表示由端点决定 |
| `PI_THINKING` | `thinking` | off/minimal/low/medium/high/xhigh |
| `PI_SESSIONS_ROOT` | `sessionsRoot` | 默认 `~/.pi-cpp/agent/sessions` |
| `PI_SYSTEM_PROMPT` | `systemPrompt` | 覆盖内置 base 提示词 |
| `PI_THEME` | `theme` | default / mono |

每个变量依次查「进程环境变量 → 项目根 `.env`（从 cwd 向上找最近的） → `~/.pi-cpp/.env` → `settings.h` 默认值」（`.env` 解析支持注释/引号/空白）。因此 shell 里 export 的 `PI_BASE_URL` 会盖过 `.env`，改 `.env` 后务必确认没有残留 export（交互模式启动行会打印实际端点）。

端点规范化（`normalize_base_url`）：去掉尾部斜杠；只有 `scheme://host[:port]`（没有路径）时补 `/v1`，例如 `https://api.xiaomimimo.com` → `https://api.xiaomimimo.com/v1`；带路径的地址（`…/openai/v1`、`…/anthropic/v1`）原样保留。

模型与 thinking 的运行期状态：`AgentSession` 持有 `Settings` 副本 + `current_model_id_`。`/model`、`/thinking` 只改内存并写会话 JSONL 的 `model_change` / `thinking_level_change` 条目（`--resume` 时恢复），不落任何配置文件；`PI_MODEL` / `PI_THINKING` 是启动默认值。

**启动时直接使用会话已有模型。** 恢复的模型或 `PI_MODEL` 已提供 id 时，两种入口都跳过列表请求。若配置过期，首次实际请求会返回服务端错误，可通过 `/model` 重选。没有模型时，单次调用同步执行 `ensure_model`，REPL 则在独立线程调用 `list_models`，由 UI 线程处理 `ModelsLoaded` 事件，优先选择第一个对话模型（跳过 `asr`、`tts`、`voice`、`embed` 等条目）。手动切换或恢复会话后，迟到的自动选择结果不会覆盖已有模型。

REPL 同时只允许一个模型列表请求。启动探测、`/model`、未缓存 id 的验证和首次 Ctrl+P 可共用该请求。列表线程只读端点配置，UI 线程更新缓存和会话。退出时通过 HTTP 客户端的取消信号中止请求并回收线程。等待模型期间按 Enter 会保留输入并在就绪后发送，Esc 或编辑会取消自动发送。

金额与单价配置已移除：单价随时变动且无法由客户端确定，用量只统计四项 token（`/cost` 查看）。

#### 工具配置与注册

启动与 `/tools` 共用 `AgentSession::load_coding_tools`，传入启动时解析的 `WebSearchConfig`。`coding_tools.cpp` 固定九个内置工具的注册顺序。`AgentSession::set_tools` 再附加 `subagent`，通过 `getParentSettings` 读取运行时配置。

- `file_tools.cpp` 和 `bash_tool.cpp` 使用 `ToolWorkspace` 解析目标路径和工作目录。普通相对路径以最近的项目根目录为起点，显式以 `..` 开头的路径以启动目录为起点。`bash` 的工作目录检查不限制命令本身的文件访问。
- `read` 按 8 KiB 分块读取，最多返回 256 KiB 正文，默认 2000 行。达到行数或字节上限时停止，仍有内容就追加截断提示。
- `web_tools.cpp` 实现 `web_fetch`、`web_search` 及搜索结果转换。搜索优先使用独立密钥。协议、主机和有效端口都一致时，搜索可以沿用对话密钥。跨来源且缺少搜索密钥时，工具在发起连接前返回配置提示。
- `web_search` 向 Messages 接口声明 `deepseek_web_search` 并关闭思考。客户端提取 `web_search_tool_result` 中的来源，只有正文时退回正文，服务端工具报错时保留错误码。

### 5.2 图片（images.cpp）

交互式 `/image` 与普通对话共用工作线程。输入必须是普通文件，最大 5 MiB、最多 `16 × 1024 × 1024` 像素。stb_image 解码为 RGBA，长边超过 2000 像素时等比缩放，再转为 PNG 并编码成 base64。发送前检查取消标记。非视觉模型会收到占位文本。

### 5.3 REPL

`repl.cpp` 管理终端生命周期、输入和主循环。`repl_events.cpp` 将 Agent 事件转换为界面事件，在锁内交换队列，释放锁后处理。`repl_render.cpp` 绘制提示符、状态栏、对话和工具输出。`repl_commands.cpp` 处理命令与选择器。

- termios raw mode（进入前保存完整终端设置，退出时原样恢复，不重建近似值；退出用 TCSANOW——macOS 上 TCSAFLUSH/TCSADRAIN 会等待 pty 输出队列排空，主端无读者时永久阻塞在 ioctl），`poll(stdin, event_pipe)` 双路循环；worker 线程跑 `AgentSession::prompt`，事件经 mutex 队列 + pipe 单字节通知送达 UI 线程渲染（UI 线程独占终端写入）。
- **键盘协议**：进入 raw mode 时发送 `CSI > 1 u` 启用 CSI-u/kitty 键盘协议（iTerm2/kitty/WezTerm 支持；不支持的终端忽略并继续发传统字节流），退出时 `CSI < u` 弹栈。按键统一经 `decode_key_event` 解码为 KeyEvent：兼容传统字节（CR/LF、BS、ESC [ 序列）与 CSI-u（`<codepoint>[;<modifiers>]u`）；Ctrl+C 等修饰键在两种编码下都映射一致。Shift+Enter（`13;1u`/`13;2u`）、Ctrl+J（`106;4u`）、Option+Enter（`ESC CR`）三种编码都映射为换行。
- **底部输入区**使用 `TIOCGWINSZ` 读取窗口尺寸，按编辑行和菜单的实际高度预留底部空间。ANSI 滚动区域（DECSTBM）将已提交的消息、流式回复、工具输出和状态栏限制在上方。等待输入时保存输出光标并定位到编辑位置，处理事件前恢复输出光标。窗口缩放后重新布局，退出时恢复全屏滚动。
- 空闲时输入 `/`，**命令菜单**在输入区上方实时列出匹配的内建命令和用户模板。内建命令与 `/help` 共用 `builtin_command_entries()`。↑/↓ 移动高亮，Tab 补全，Enter 执行。菜单和模型选择器共用 `pi/app/selection.h` 的滚动逻辑，最多显示 8 条，空间允许时提示剩余数量。
- 输入不带参数的 `/model` 时，REPL 在后台刷新 `GET /models`，完成后在输入区上方打开**模型选择器**。↑/↓ 移动高亮，Enter 确认，Esc 或 Ctrl+C 取消，其他按键不修改输入。`*` 标记当前模型。请求失败或列表为空时，REPL 提示原因并建议使用 `/model <id>`。
- **多行输入**可通过 Shift+Enter、Ctrl+J 或 Option+Enter 插入换行。长行按显示宽度自动折行，中文和全角字符按两列计算。输入区向上扩展，空间不足时优先显示光标所在行。
- 行编辑：逐字符回显、Backspace（按 UTF-8 序列删除）、左右方向键、Home/End、Ctrl+L 重绘；Esc 序列后续字节带超时读取（裸按 Esc 不再挂起 UI）。
- 流式快捷键：Enter=steer（整行入队）、Esc=abort、Ctrl+C=退出（二次确认，流式中始终生效）。
- **Ctrl+C 退出路径**：abort → kill 子进程组 → **先恢复终端再 join worker**。worker 尚未收尾时提示「等待运行中的任务结束，Ctrl+C 可立即退出」——终端已回到 cooked 模式，此后的 Ctrl+C 以 SIGINT 直接终止进程，不会被卡在 raw mode（raw mode 下 ISIG 关闭，Ctrl+C 是死键）。
- 空闲快捷键：Ctrl+P=循环切换模型（优先端点 `GET /models` 列表，失败回退内置表）、Ctrl+C=退出。
- 状态栏：`[model=..] [thinking=..] [mem <驻留内存> peak=..]`；模型未确定时显示 `[model=未选择]`，此时普通输入会被拦下并提示用 `/model` 选择（避免向端点发送空 model）。单价无法确定，状态栏不显示金额；token 用量用 `/cost` 按需查看。内存指标针对实际运行的 `picpp` 进程；Linux 读取 `/proc/self/status` 的 `VmRSS`；macOS 用 `task_vm_info` 的 `phys_footprint`（与「活动监视器」同口径，含压缩页）。
- 启动默认**新会话**（每次启动一个 JSONL 文件）；`--resume [id]` 或 `/resume` 恢复后逐条回放对话，单条用户和助手正文最多展示 2000 字节，工具结果最多 500 字节。
- 主题：`theme` 结构体集中在 `include/pi/app/theme.h`（提示符/用户/工具/错误/次要信息），目前内置 default 与 mono，用 `PI_THEME` 选择（预留自定义扩展）。
- `/thinking` 与 `/model` 一致：无参数打开 ↑/↓ 选择器（off/minimal/low/medium/high/xhigh），Enter 确认、Esc 取消；`/thinking <级别>` 直接设置。不做模型能力校验，真实请求报错时终端提示“可能是模型不支持该 thinking 级别”。
- 内置命令有 /help /model /thinking /compact /clear /new /resume /sessions /image /tools /skills /memory /cost /context /quit。用户模板从 `~/.pi-cpp/templates/<name>.md` 加载，通过 `/<name> 参数` 调用。`/context` 用 `estimate_context_tokens` 显示上下文估算与模型上限占用，计算示例见 [教程第 11 章](tutorial/11-sessions.md)。`/cost` 显示当前会话、最近一次调用与进程累计的 input/output/cacheRead/cacheWrite/total 五项 token 数，不换算金额。`/clear` 新建会话文件，旧历史仍可恢复。两种模式都在启动时装配编码工具，`/tools` 仅重新加载。skills 在 AgentHarness 构造时注入 system prompt。
- 管道模式（非 TTY 或带参数）：`picpp "prompt" [--image path]`，订阅事件流式打印 + usage 行；退出前 kill 全部子进程组，避免 bash 工具遗留孤儿进程。

## 6. 并发模型

| 线程 | 运行 | 阻塞点 |
|---|---|---|
| UI（主线程） | REPL poll 循环 | `poll(stdin, event_pipe)`，从不阻塞 agent 工作 |
| Run 线程 R1（REPL 每次 prompt 新建） | `/image` 先加载并编码普通文件，随后与文本共用 `AgentSession::prompt` → `run_agent_loop` | 图片处理、transport 内 HTTP、工具 join |
| 工具线程 T1..Tn（每批次，上限 8） | `AgentTool::execute` | 工具工作、子 agent |
| 子 agent | 父工具线程内联（不跳线程） | 自身 HTTP |

- 对话和模型发现线程通过互斥锁保护的双端队列传递事件。队列从空变为非空时立即用管道唤醒 UI 线程。相邻的文字增量最多合并到 16 KiB，工具事件和结束事件各自保留。工具工作线程只写各自的执行结果。
- `Agent::abort()` 设置共享取消信号。HTTP 客户端和工具在执行时检查该信号。Shell 终止命令进程组，文件遍历返回已收集的结果。子 Agent 用监视线程转发取消请求。
- **死锁规避**：每个批次拥有独立工作线程（嵌套批次不等待父批次的线程名额）；嵌套深度/轮次上限；子 agent 状态隔离（仅共享 abort atomic）。
- **锁与共享状态清单**：`JsonlSessionStorage::mutex_`（会话条目/索引）、`uuidv7` 内部互斥（条目 id 生成）、`AgentSession::usage_mutex_`（token 用量累计）、`Agent::state_mutex_`（状态快照）、`PendingMessageQueue` 自带互斥。规则：跨线程共享状态要么加锁，要么只在 run 线程写。
- **tsan 验证**：CI 使用 `PI_SANITIZER=thread` 检查并发访问；包括多线程会话追加、工具批次和子 agent 用例。

## 7. Wire 协议细节（DeepSeek）

| 特性 | 发送 | 接收 |
|---|---|---|
| 流式 | `stream:true` + `stream_options.include_usage` | 末 chunk usage |
| thinking | `thinking:{type:"enabled"/"disabled"}` + `reasoning_effort`（thinkingLevelMap 映射，如 high→"high"、xhigh→"max"） | `reasoning_content` delta → thinking 块 |
| thinking 回放 | assistant 消息 `reasoning_content:<joined thinking>` | — |
| 工具 | `tools:[{type:"function",function:{name,description,parameters}}]` | delta.tool_calls 按 index 累积 |
| 图片 | 非视觉模型降级为占位文本（不发 image_url） | — |
| 缓存用量 | — | `prompt_tokens_details.{cached_tokens,cache_write_tokens}` → cacheRead/cacheWrite |

## 8. 与 pi 的映射关系

| pi (TS) | pi-cpp |
|---|---|
| `packages/ai/src/types.ts` | `include/pi/ai/types.h` |
| `packages/ai/src/models.ts` + models.generated.ts | `model_registry.h/cpp`（deepseek 子集） |
| `packages/ai/src/providers/openai-completions.ts` | `src/ai/openai_request.cpp`、`src/ai/openai_transport.cpp` |
| `packages/ai/src/providers/transform-messages.ts` | `src/ai/openai_request.cpp` 的 `convert_messages` |
| `packages/ai/src/utils/json-parse.ts` | `src/ai/json_util.cpp` |
| `packages/ai/src/utils/event-stream.ts` | sink 回调（无异步流对象） |
| `packages/agent/src/agent.ts` | `include/pi/agent/agent.h` + `src/agent/agent.cpp` |
| `packages/agent/src/agent-loop.ts` | `src/agent/agent_loop.cpp`、`src/agent/tool_executor.cpp` |
| `packages/agent/src/harness/session/jsonl-storage.ts` | `src/harness/session.cpp`、`src/harness/session_codec.cpp` |
| `packages/agent/src/harness/session/session.ts` | `src/harness/session.cpp` 的 `Session` |
| `packages/agent/src/harness/session/jsonl-repo.ts` | `src/harness/jsonl_repo.cpp` |
| `packages/agent/src/harness/compaction/compaction.ts` | `src/harness/compaction.cpp`、`src/harness/compaction_summary.cpp` |
| `packages/agent/src/harness/compaction/utils.ts` | `extract_file_ops_from_message`、`serialize_conversation` |
| `packages/agent/src/harness/skills.ts` | `src/harness/skills.cpp` |
| `packages/agent/src/harness/prompt-templates.ts` | `src/harness/prompt_templates.cpp` |
| `packages/agent/src/harness/system-prompt.ts` | `src/harness/system_prompt.cpp` |
| `packages/agent/src/harness/agent-harness.ts` | `src/harness/agent_harness.cpp`（裁剪版） |
| `packages/agent/src/harness/messages.ts` | 常量内联于 compaction/session |

## 9. 测试策略

| 测试 | 手法 | 对照 |
|---|---|---|
| http_client_test | 本地原始报文、截断、重定向、代理、解压、取消和回调异常 | HTTP/1.1 |
| tls_test.py | 临时证书与本地 HTTPS 服务，通过真实 CLI 验证流式对话和证书拒绝路径 | TLS、SSE |
| model_registry_test | 检查内置元数据、同族推断、通用默认值和远端列表 | GET /models |
| openai_mini_test | 模拟 HTTP 分块响应，检查事件字段、尾帧和提前停止 | SSE 回调 |
| sse_parser_test | 分帧/CRLF/多行/增量/注释 | — |
| transport_test | **fake_http_server**（POSIX socket，脚本化 SSE 帧 + 逐帧延迟）+ 请求体断言 | openai-completions wire 格式 |
| agent_loop_test | **ScriptedTransport**（按序回放脚本回合） | agent-loop.test.ts 场景（事件序列、并行/串行、terminate、steer、abort） |
| tool_executor_test | 串并行模式下检查事件线程、消息顺序与异常处理 | 工具批次 |
| coding_tools_test / web_tools_test | 隔离工作区和本地 HTTP 服务 | 文件、Shell 和联网工具 |
| repl_test.py | 通过伪终端向真实程序发送按键，回环服务驱动读取文件与后续回答 | REPL 输入、事件、渲染、退出 |
| session_test / session_codec_test | 临时目录与 JSONL 记录往返 | jsonl-storage/session 行为 |
| compaction_test | 纯函数（估算/切点/文件操作） | compaction.test.ts 核心 |
| skills_test / templates_test | 临时目录加载 + 占位符替换 | skills/prompt-templates 行为 |
| subagent_tool_test | 脚本化 transport + 真实线程 | 嵌套/轮次/深度/abort 链 |

测试设施位于 `tests/test_utils/`。`fake_http_server.h` 提供回环 HTTP 服务，`scripted_transport.h` 回放模型事件，`isolated_home.h` 为应用测试隔离 HOME 和当前目录。

## 10. 已知裁剪与差异

0. **平台范围**：macOS 与 Linux（POSIX）。Windows 原生不支持——REPL（termios/poll）与 Shell（fork/exec、/bin/sh）依赖 POSIX，Windows 用户请用 WSL；`FileSystem`/`Shell` 已是接口（env.h），未来若需原生 Windows 支持可新增 `WindowsShell`/Console 后端而不动上层。
1. **单 provider**：仅 OpenAI-completions wire（deepseek 端点），无 OAuth/浏览器代理/多 provider/图片生成。
2. **内置 OpenAI 客户端**（`src/ai/openai_mini.cpp`）使用 `net::HttpClient` 和 `SseParser`，通过请求与消息的 `extra` 字段传递 DeepSeek 的推理参数。
3. **AgentHarness 裁剪**：无完整事件 hook 系统（before_agent_start/before_provider_request 等），保留消息持久化 + 手动压缩 + 模型/thinking 恢复。
4. REPL 支持命令菜单、Tab 补全和进程内输入历史。流式回复期间可以编辑草稿并按 Enter 排队发送。命令菜单和模型切换仅在空闲时可用。
5. **compaction 简化**：只有手动压缩；split-turn 的 turn-prefix 摘要复用主摘要生成函数；无 branch summarization。
6. **skills 忽略文件**：不实现 .gitignore 匹配（目录遍历固定排除 .git/build/node_modules）。
7. **bash 工具**：POSIX `/bin/sh`，无伪终端/交互式命令支持；支持 `options.env` 环境覆盖。**无人工确认审批**（pi 的审批流未移植）：agent 自主执行任意 shell 命令（cwd 限定在 workspace 内，但命令内容不受限），仅建议个人终端使用。

## 11. 构建与验证

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
./build/picpp                        # 交互 REPL
./build/picpp "prompt"               # 管道一次性对话（自动读 .env）

# ThreadSanitizer（网络受限时可用 FETCHCONTENT_SOURCE_DIR_* 复用 build/_deps 已下载的依赖源；
# stb 已 vendor 在 third_party/stb/，无需拉取）
cmake -S . -B build-tsan -G Ninja -DPI_SANITIZER=thread \
  -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=build/_deps/googletest-src
cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure
```

格式检查：`python3 scripts/check_format.py`，修复：追加 `--fix`。CI 对 PR/push 修改的项目 C++ 文件执行检查，使用 clang-format 18；脚本会校验 `--version` 主版本，不一致（如 Homebrew 的 19+）直接报错退出，避免聚合初始化、行尾注释对齐等规则差异造成本地与 CI 结果相反（`--allow-any-version` 可绕过）。

Linux 上若 TSan 在启动时报 `unexpected memory mapping`，可用
`setarch x86_64 -R ./build-tsan/pi_tests` 仅关闭该测试进程的地址随机化；Linux CI 使用相同方式启动，
不修改系统全局设置。

代码风格：`.clang-format`（Google 基础 + Allman 大括号 + 4 空格缩进 + 100 列 + include regroup），`clang-format -i $(find include src apps tests -name '*.cpp' -o -name '*.hpp' -o -name '*.h')`。

**CI**：`.github/workflows/ci.yml` 在 push/PR 时跑 macOS 14 与 Ubuntu 24.04 双平台矩阵（警告视为错误的构建、单测、TSan、ASan/UBSan）及修改文件的 clang-format 18 检查。Linux 平台以此为准；本地改动若涉及 env/repl/tools 等平台相关代码，请确认 CI 两个平台都绿再合并。

## 12. 维护指南（人工维护必读）

### 12.1 必须保持的不变量

1. `tool_executor.cpp` 的 `execute_tool_calls_parallel` 收集工作线程的完成顺序，由对话线程派发事件。终端写入交给 UI 线程。
2. **会话存储线程安全**：`JsonlSessionStorage` 的所有公开方法都假设被 UI 线程与 run 线程并发调用。新增方法必须持有内部 mutex；「读末尾 + 追加」的复合操作必须走 `append_child`（单次加锁），拆成多个独立加锁调用会破坏父链。对象经 shared_ptr 共享、只允许移动（拷贝被禁用，见 session.h 注释）。
3. **请求体只构造一次**：`build_chat_request_body` 是唯一的序列化点；HTTP 层按 const 引用发送，不得再 parse/改写请求体（否则又会退化成整包拷贝）。
4. **`stream_chat`** 通过 `Error` 事件报告请求失败。除调用方的 sink 外，传输层应在内部处理异常。
5. **用量统计**：`AgentSession` 的 token 累计值（`session_usage_`/`all_time_usage_`/`last_turn_usage_`）写入必须持 `usage_mutex_`，读取同样加锁。只累计四项 token，不涉及金额。
6. **行为规范是 pi 的 vitest 套件**：agent_loop / compaction / session / transport 的语义对照 pi 对应测试，改动行为时同步更新本仓库对应测试与本文档。
7. 工具抛出的异常由 `execute_prepared` 统一转换为错误结果。模型参数的预期错误应提供明确的诊断信息。
8. **头文件只放 `include/pi/<层>/`**：`src/` 只放 `.cpp`，不给 `src` 设置头文件搜索根（`pi_tests` 已不再 `-I src`），避免同一模块出现两套 include 根。

### 12.2 新增 provider / 模型 / 工具 / 命令

| 改动 | 位置 |
|---|---|
| 内置模型 | `src/ai/model_registry.cpp` 的 `models()`（只读表，没有运行时注册） |
| 端点兼容 | `src/ai/openai_request.cpp` 的 `is_deepseek`（只有 DeepSeek/通用两类，新增 provider 时再加分支并补测试） |
| 编码工具 | 在 `src/tools/` 实现工厂，在 `coding_tools.cpp` 的 `make_coding_tools` 中注册。`executionMode=Sequential` 可强制整批串行 |
| slash 命令 | `src/app/repl_commands.cpp` 的 `handle_command`（按现有 if 链追加）；用户模板放 `~/.pi-cpp/templates/<name>.md` |
| 会话 JSONL 格式 | `src/harness/session.cpp` 管理 version-3 头部，`src/harness/session_codec.cpp` 的 `session_entry_from_json` 解析条目，格式变更需要兼容旧文件 |

### 12.3 提交前检查清单

1. `cmake --build build && ctest --test-dir build --output-on-failure` 全绿（真实联网用例默认跳过，`PI_LIVE_NET_TESTS=1` 启用）。
2. 检查 REPL 时，用 `ctest --test-dir build -R pi_repl_test --output-on-failure` 运行伪终端测试。需要 POSIX 和 Python ≥ 3.8。
3. 涉及并发或线程改动时运行 TSan，见第 11 节。
4. 用 `python3 scripts/check_format.py` 检查改动文件。
5. 行为变更需同步测试、README 与本文档。

### 12.4 资源和失败边界

- `src/harness/posix_shell.cpp` 独立负责进程执行；管道由 `UniqueFd` 管理，子进程由作用域守卫终止和回收。fork 后的子进程只调用 async-signal-safe 操作，工作目录/exec 失败经专用管道报告。取消、超时和输出回调异常均释放描述符。
- `src/net/socket.cpp` 通过 `UniqueFd` 和 OpenSSL 智能指针管理连接。同步回调抛异常时，HTTP 客户端释放连接并向调用方传播异常。SSE 解析统一使用 `pi::SseParser`。
- `Agent` 在所有退出路径恢复 idle 并通知等待者。同一事件继续通知其余监听器后再报告首个监听器异常；失败事件的监听器再次抛错时，异常传播给调用者。
- `AgentHarness` 检查消息和配置的持久化结果。配置写入失败不会改变运行配置；消息写入失败会报告运行错误，不宣称已保存。手动压缩失败会通过 `/compact` 的返回值报告给用户。
- REPL 命令错误显示在终端，运行作用域保证恢复终端设置；非交互入口捕获异常并以非零状态退出。
- `terminal_input.cpp` 解码按键，`repl_commands.cpp` 负责命令，`repl_events.cpp` 和 `repl_render.cpp` 分别处理事件与显示。

PTY 冒烟覆盖跳过模型探测、慢响应期间输入与退出、手动选模优先级、菜单（↑/↓ 选择 + Tab 补全）、`/model` 选择器、Shift+Enter、Ctrl+J、底部输入区、窗口缩放、回复期间的中文编辑、Ctrl+C 退出与终端设置恢复。
macOS 构建与检查由 CI 执行，本地未运行。
