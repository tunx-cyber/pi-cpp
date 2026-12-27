# 第 11 章　关掉程序后怎样接着聊

[教程首页](../TUTORIAL.md)

**目标**　从两次网络请求还原四条本地消息，知道会话怎样追加、校验和重放。区分原始历史、发给模型的上下文和进程的内存占用。

## 亲眼看见保存了哪些记录

```bash
python3 docs/tutorial/lab.py ./build/learn/picpp --history
```

脚本在客户端退出后、清理临时目录前读取客户端实际写出的文件。只显示类型和角色，用行号代替较长的 ID。默认模型下能看到这样的结构。

```text
1  parent=-  session
2  parent=-  model_change
3  parent=2  thinking_level_change
4  parent=3  active_tools_change
5  parent=4  message user
6  parent=5  message assistant
7  parent=6  message toolResult
8  parent=7  message assistant
```

先读第 5 到 8 行。用户说 `read`，助手请求调用工具，工具返回结果，助手给出最终回答。这解释了为什么有两次 POST，文件里却有四条消息。对比第 9 章还有一个小区别，磁盘上的角色写作 `toolResult`，发往兼容端点时映射成 `tool`。

第 1 行是文件头。第 2 到 4 行记录模型、思考级别和启用工具等状态。第二行没有父条目，因为头部是整份会话的元数据，不参与消息树。

用交互模式再试一次。输入 `read`，待回答结束后输入 `/sessions`。`/new` 开一个新会话，再用 `/sessions` 找到首条消息是 `read` 的那行。列表从 0 编号，以这次显示的方括号内的数字为准。例如旧会话标为 `[1]` 就输入 `/resume 1`。观察回放后用 `/quit` 退出。演示中的恢复要在同一次脚本运行里完成。

```bash
python3 docs/tutorial/lab.py ./build/learn/picpp --repl --history
```

## 为什么一行一个 JSON

内存中的对象随进程结束而消失。把对象转换成可写入文件的形式叫**序列化**，从文件还原对象叫**反序列化**。JSONL 每一行都是一个独立的 JSON 值。消息正文里的换行会转义为 `\n`，不会拆成两条记录。

1. [JsonlSessionRepo](../../src/harness/jsonl_repo.cpp) 按工作目录归类会话。默认在 `~/.pi-cpp/agent/sessions` 下，目录名经过编码。例如 `/home/me/demo` 对应 `--home-me-demo--`，文件名含时间和会话 ID。`/sessions` 逐行扫描元数据和预览。`/resume` 先只读各个会话的文件头来选择文件，再逐行解析选中的 JSONL，避免把整份文件的原文和消息对象同时保存在内存里。
2. [session_codec.cpp](../../src/harness/session_codec.cpp) 规定字段和内部对象的转换。文件头含 `type`、数值 `version`（当前为 3）、`id`、`timestamp` 和 `cwd`。工具结果额外存 `toolCallId`、`toolName` 和 `isError` 等字段。
3. [AgentHarness](../../src/harness/agent_harness.cpp) 订阅 `MessageEnd` 来保存消息。因此屏幕逐段输出一整句，落盘的是完成的消息。模型、思考级别等变化也能单独追加。
4. [append_child](../../src/harness/session.cpp) 在同一把锁内分配条目 ID、关联当前末端、追加文件并更新内存索引。文件操作委托给 [FileSystem](../../src/harness/env.cpp)。这个锁协调同一存储对象的线程。多个独立进程同时写同一份文件时不能靠它互斥。

追加可以省去每发一条消息就重写整个文件的成本。写入通常还经过用户态和内核缓冲，成功返回与突然掉电后一定可恢复是两种保证。重新打开时，`JsonlSessionStorage::open` 检查文件头，拒绝重复 ID 和不存在的父条目。最后一条非空记录若连 JSON 都解析不了，会尝试用之前完整的前缀修复文件。中间行损坏、结构字段错误等按错误处理。可以读 [TruncatedTailLineIsRepairedOnOpen](../../tests/harness/session_test.cpp) 验证这条边界，练习无需改动真实历史。

### 小旁注　为什么 ID 不直接取秒数

同一秒内可以追加好几条消息。[uuidv7](../../src/harness/uuid.cpp) 把毫秒时间、序列状态和随机位组合成 16 字节标识。`>>` 把所需高位移到低位，`&` 保留选出的位，`|` 填入固定标志，再格式化成十六进制文本。函数内的 `static` 变量跨调用保留，互斥锁保护生成器共享状态。这里的 `system_clock` 表示日历时间。计算命令超时用的 `steady_clock` 关注经过的时长。

## 磁盘是一串记录，逻辑上可以是一棵树

下面是为了推演压缩过的示意数据，省略了消息本体等必需字段，不要拿它覆盖会话文件。

```text
A  parent=null   用户提问
B  parent=A      第一份回答
C  parent=A      另一份回答
```

若当前叶子是 C，`get_path_to_root` 从 C 反向跟到 A，再反转得到 A、C。B 也在文件中，却不属于这条分支。日常追加时以当前叶子为父节点，通常看到一条直线。这个例子用来理解数据结构。

`Session::build_context` 先收集当前分支的条目下标，按顺序恢复模型、思考设置和工具名称，再复制需要保留的消息。`AgentHarness::reload` 先恢复构造时的默认值，再应用读到的状态，避免把另一个会话的设置带过来。启动代码随后还会装配内置工具。

最后对照 [write_conversation](../../src/app/conversation_format.cpp)。它逐条给消息加上角色标签，直接写入终端。用户和助手的正文每条最多显示 2000 字节，遇到跨越边界的 UTF-8 字符会退回该字符开头。`...(truncated)` 表示显示时截短了某段文字，仅凭这行提示无法判断磁盘记录是否完整。

## 为什么长对话需要摘要

模型一次能处理的输入输出量有限，单位叫 **token**。模型的分词规则决定一段文字对应多少 token。UTF-8 字节数、终端列宽、token 数量分别服务于不同目的。

| 查看方式 | 度量的对象 |
|---|---|
| `/memory` | 本机 `picpp` 进程的内存，和模型窗口大小无直接换算关系 |
| `/cost` | 已报告的输入、输出和缓存等用量，按当前会话、最近调用、进程累计区分 |
| `/context` | 根据历史用量和新增消息估算下次使用的上下文 |
| `/compact` | 主动请模型总结早期内容，保留近期消息 |

[estimate_context_tokens](../../src/harness/compaction.cpp) 从最新一条消息向前查找。遇到正常停止、达到长度限制或要求工具调用的助手消息，且它的用量大于零，就用该值加上后续消息的估算。实验服务没有发送用量，程序会逐条估算全部消息。

**算一遍**　每条消息的文本按 `std::string::size()` 统计 UTF-8 字节数，除以 4 后向上取整，每张图片另加约 1200 tokens。“你好”占 6 字节，附上一张图片后约为 `ceil(6 / 4) + 1200 = 1202`。可对照 [EstimateTokensImageBlock 测试](../../tests/harness/compaction_test.cpp)。这是粗估，实际用量由模型端给出。

手动压缩按下面的过程执行。

- `prepare_compaction` 从近期消息向前累计，寻找合适的切点。默认 `keepRecentTokens` 为 20000，切点尽量避免让一段保留历史以孤立的工具结果开始。
- [compaction_summary.cpp](../../src/harness/compaction_summary.cpp) 组织待摘要内容。还会考虑已有摘要、文件读写信息和被切开的轮次。生成摘要本身需要调用模型。
- 成功后追加 `compaction` 条目，存下摘要和 `firstKeptEntryId`。重建上下文时，用一条带摘要的用户消息，再接从这个 ID 起保留的消息。旧记录仍留在磁盘，不能用压缩来删除敏感记录。当前版本只在用户手动执行 `/compact` 时压缩。

## 还有哪些东西会影响发出的内容

**图片**　`/image <路径>` 在后台处理本地普通文件，Esc 可以取消请求。若取消时仍在解码，工作线程在处理完这张图片后检查取消标记，跳过发送。[images.cpp](../../src/app/images.cpp) 以二进制模式读入，先检查输入文件大小（最多 5 MiB）和像素数（最多 `16 × 1024 × 1024`）。`stb` 把图片解码为 RGBA，红、绿、蓝、透明度各占一个字节。1000 × 1000 像素光是这块像素数组就约占 400 万字节。长边超过 2000 像素时等比例缩小，再编码为 PNG。`ScopeExit` 负责调用对应的 C 库释放函数。

Base64 每 3 个原始字节拆成 4 组 6 位值，映射为可打印字符，尾部按需补 `=`，体积通常增加约三分之一。它让二进制内容可以放进 JSON 字符串，任何拿到数据的人都能解码。模型支持视觉时，请求转换层可以构造 `data:image/png;base64,...`。不支持时转换为占位文本。

**技能与模板**　[技能加载](../../src/harness/skills.cpp) 从 `~/.pi-cpp/skills` 等目录读取技能信息，整理成清单，由 [系统提示构造器](../../src/harness/system_prompt.cpp) 拼入基础提示。[提示模板](../../src/harness/prompt_templates.cpp) 则从 `~/.pi-cpp/templates` 加载，例如 `explain.md` 的正文为 `解释 $1，重点看 $2`，输入 `/explain socket 超时` 会展开成 `解释 socket，重点看 超时` 再开始一轮。模板占位符由程序解析，`$@` 可以引用全部参数。

**自测**　分支上有顺序为 A、B、C、D 的四条普通消息，随后追加压缩条目 E，`firstKeptEntryId` 是 C，之后又来了普通消息 F。恢复后交给模型哪些消息？

<details><summary>核对答案</summary>

摘要、C、D、F。E 提供摘要和切点。A 和 B 的原文仍在磁盘记录中，重放上下文时由摘要替代。

</details>

---

上一章 [文件、管道与子进程](10-processes.md)　·　下一章 [验证、调试与第一次改动](12-practice.md)
