# pi-cpp

pi（TypeScript 终端 Agent）的 C++ 移植版。最核心的 agent 功能：流式对话、工具调用、模型切换、多 agent（子 agent 嵌套）、会话持久化/恢复、上下文压缩、skills、slash 命令。

## 平台支持

| 平台 | 状态 |
|---|---|
| macOS（arm64/x86_64） | ✅ 开发与验证平台（单测 + tsan + REPL 实测） |
| Linux | ✅ CI 验证（GitHub Actions：Ubuntu 24.04 构建 + 单测 + tsan） |
| Windows | ❌ 原生不支持（REPL/Shell 依赖 POSIX）。请使用 **WSL** 运行 |

## 构建

构建需要 CMake ≥ 3.16、支持 C++17 的编译器和 OpenSSL ≥ 1.1.1。以下命令使用 Ninja。安装 zlib 可让 `web_fetch` 解压 gzip 和 deflate，缺少 zlib 时客户端请求未压缩的正文。

```bash
# Ubuntu / Debian
sudo apt-get install build-essential cmake ninja-build libssl-dev ca-certificates zlib1g-dev

# macOS
brew install cmake ninja openssl@3
export OPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
```

默认构建通过 FetchContent 下载 GoogleTest。只构建终端程序时可加 `-DBUILD_TESTING=OFF`。nlohmann-json 和 stb 随项目放在 `third_party/`。

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

## 使用

```bash
# 交互式 REPL
./build/picpp

# 一次性对话（管道模式）
./build/picpp "用一句话介绍你自己"
echo "hello" | ./build/picpp

# 图片输入（deepseek 当前不支持图片，自动降级为占位文本）
./build/picpp "这是什么" --image photo.png

# 恢复到指定历史会话继续对话（id 支持前缀；不带 id 恢复最近会话）
./build/picpp --resume <id> "继续刚才的任务"
```

### 配置（只用环境变量，没有配置文件）

所有配置都来自环境变量，**不再读写 `~/.pi-cpp/settings.json`**（旧文件会被忽略，可以删掉）。变量查找顺序：

1. 进程环境变量
2. 项目 `.env`（从当前目录向上找最近的）
3. `~/.pi-cpp/.env`（全局）
4. 代码里的默认值（`settings.h`）

`.env` 解析支持 `#` 注释与引号；进程环境变量优先于 `.env`（`PI_BASE_URL` 在 shell 里 export 过时，改 `.env` 不会生效）。

| 变量 | 作用 | 默认 |
|---|---|---|
| `PI_API_KEY` | API key（最高优先级） | — |
| `OPENAI_API_KEY` | API key（回退） | — |
| `PI_BASE_URL` | OpenAI 兼容端点；**裸域名自动补 `/v1`**，带路径原样使用 | `https://api.deepseek.com` |
| `DEEPSEEK_SEARCH_BASE_URL` | 搜索服务地址，客户端追加 `/messages` | `https://api.deepseek.com/anthropic/v1` |
| `DEEPSEEK_SEARCH_API_KEY` | 搜索专用密钥 | 仅同源时可回退到对话密钥 |
| `PI_MODEL` | 模型 id；不写则由端点 `GET /models` 决定 | 空 |
| `PI_THINKING` | thinking 级别：`off/minimal/low/medium/high/xhigh` | `off` |
| `PI_SESSIONS_ROOT` | 会话目录 | `~/.pi-cpp/agent/sessions` |
| `PI_SYSTEM_PROMPT` | 覆盖内置 base 系统提示词 | 内置 |
| `PI_THEME` | 主题：`default` / `mono` | `default` |

网络层使用 HTTP/1.1，HTTPS 由 OpenSSL 校验证书链和主机名。私有 CA 可通过进程环境变量 `SSL_CERT_FILE` 指定。代理配置也从进程环境读取，支持 `http_proxy`、`https_proxy`、`all_proxy`、`no_proxy` 及对应大写形式。代理地址可写成 `http://host:port`，HTTPS 请求通过 CONNECT 建立隧道。当前支持无需鉴权的 HTTP 代理，`localhost`、`127.0.0.0/8` 和 `::1` 直连。

启动时会向端点 `GET /models` 校验配置的模型：不在列表里（换了端点/key、或恢复的旧会话）就自动切到端点里第一个**对话**模型（跳过 `*-asr`、`*-tts-*`、embedding 等条目）并打印提示。交互模式启动行会显示 `模型：<id>（<端点>）`。

`/model` 与 `/thinking` 的切换只影响**当前会话**（记录写进会话 JSONL，`--resume` 时恢复），不再持久化到任何配置文件；想改默认值就改上面的环境变量。

请求链路：key 注入传输层后，发送时放入 HTTP 头 `Authorization: Bearer <key>`；context compaction 与子 agent 通过 `getApiKey` 回调按需获取；DeepSeek `web_search` 工具会同时发 `x-api-key` 与 `Authorization` 两个头（兼容官方端点与 Anthropic 兼容代理）。搜索优先使用 `DEEPSEEK_SEARCH_API_KEY`。搜索和对话端点协议、主机、端口全部相同时可沿用对话密钥。跨来源且未配置搜索密钥时，工具会在连接前返回错误。

REPL 命令：`/help /model /thinking /compact /clear /new /resume /sessions /image /tools /skills /memory /cost /context /quit`。

- `/sessions` 列出历史会话（序号 / 时间 / 首条消息预览 / 消息数，标出当前会话）；流式扫描元数据，不把整份会话读进内存
- `/resume` 恢复最近会话；`/resume <序号>` 或 `/resume <id 前缀>` 恢复到指定会话（类似 `claude --resume`）
- `/model` 无参时请求 OpenAI 兼容端点的 `GET {baseUrl}/models`，用 ↑/↓ 选择、Enter 确认、Esc 取消；`/model <id>` 直接切换，`Ctrl+P` 循环切换
- `/thinking` 无参时同样用 ↑/↓ 选择（off/minimal/low/medium/high/xhigh），`/thinking <级别>` 直接设置；不做模型能力预校验，真实请求失败会把错误显示出来
- 默认模型不写死：`PI_MODEL` 没设置时取端点 `GET /models` 里第一个对话模型；端点不可达时状态栏显示 `[model=未选择]`，选好模型前不会发送请求
- 端点只返回模型 id：`deepseek-*` 等远端 id 会自动继承同族模型的能力（reasoning / thinking 映射 / 上下文窗口），因此 `/thinking` 对这类模型仍可用（off/high/xhigh）
- `/cost` 显示当前会话、最近一次调用与进程累计的 input / output / cacheRead / cacheWrite / total token 数。单价无法确定，因此只记录 token，不显示金额
- `/context` 显示当前上下文的 token 估算（字符数/4，图片按 4800）与模型上限占用百分比
- `/compact` 手动压缩上下文（worker 线程执行，压缩期间 Esc 可取消）；**不再自动压缩**，长会话由 `/context` 观察、需要时手动压缩
- 启动默认**新会话**；`--resume [id]` 或 `/resume` 恢复历史，恢复后会回放完整对话
- 主题：`PI_THEME=default|mono`（或 `NO_COLOR=1` 强制无颜色）

- 输入 `/` 唤起命令菜单（实时过滤）：`↑`/`↓` 选择、`Tab` 补全、`Enter` 执行
- 输入：`Enter`=提交，`Shift+Enter`/`Ctrl+J`/`Option+Enter`=换行（多行输入；Shift+Enter 需终端支持 CSI-u/kitty 键盘协议：iTerm2/kitty/WezTerm）
- 流式中：`Enter`=steer（排队下一句）、`Esc`=abort、`Ctrl+C`=退出（确认）、`Ctrl+P`=切模型、`Ctrl+L`=重绘
- 编码工具默认启用：read / bash / edit / write / grep / find / ls / web_fetch / web_search + subagent（子 agent 嵌套），`/tools` 可重新加载。web_search 走 DeepSeek Anthropic 兼容 Messages API 的联网工具（服务端声明 `deepseek_web_search`，关闭思考 = 普通联网搜索，由服务端检索并返回 `web_search_tool_result`），密钥配置见上表。**注意：bash 工具无人工确认审批**，agent 会自主执行 shell 命令，仅建议个人终端使用
- skills：`~/.pi-cpp/skills/**/SKILL.md` 启动时加载并写入 system prompt（模型按 location 自行读取）；`/skills` 查看清单
- 会话保存在 `~/.pi-cpp/agent/sessions/<cwd>/<ts>_<id>.jsonl`（pi 兼容 version-3 格式），重启后 `/resume` 恢复
- 用户模板：`~/.pi-cpp/templates/<name>.md` → `/<name> 参数`（支持 `$1`/`$@`/`${@:N:L}`）

## 架构

主调用链为 `app(REPL) → harness → agent → ai`。`ai` 和应用层的联网工具共用 `net`。完整技术细节（wire 协议、并发模型、会话格式、与 pi 的映射、测试策略）见 [docs/TECHNICAL.md](docs/TECHNICAL.md)。

```
include/pi/
├── net/      socket.h 管理 TCP 和 TLS，http_client.h 提供 HTTP/1.1 请求与流式回调
├── ai/       types.h 定义消息、工具、模型信息和流式事件
│             model_registry.h 提供内置模型元数据、同族能力推断和 GET /models
│             transport_adapter.h 声明传输接口、OpenAI 适配器及其工厂
│             openai_mini.h 提供轻量 OpenAI 客户端
│             sse_parser.h 解析 SSE 帧，json_util.h 容错解析 JSON
├── agent/    Agent（prompt/steer/abort/reset/subscribe/waitForIdle）
│             agent_loop（双队列注入时机、串/并行工具批次、钩子、terminate 语义）
│             json_schema（内置轻量 JSON Schema 校验）、subagent_tool（嵌套/事件转发/abort 链/深度轮次防护）
├── harness/  Session（JSONL version-3，线性历史）+ JsonlSessionRepo
│             compaction（切点/估算/摘要）、skills（SKILL.md）、prompt_templates
│             AgentHarness（消息持久化 + 模型/thinking 恢复）
│             env（POSIX FileSystem + Shell，abort 感知）
└── app/      settings（按 cwd 持久化）、images（stb ≤2000px resize + base64）
              commands（slash + 编码工具）、repl（raw mode + 事件泵 + 状态栏 + 进程内存监控）
```

并发模型：阻塞 + 线程池。agent 循环单线程阻塞执行；每个工具批次创建最多 8 个工作线程并从队列领取任务；子 agent 在父工具线程内联（不跳线程）。前置/后置钩子和事件只在 run 线程执行，经 mutex+pipe 送到 UI 线程。

## 测试

```bash
# 默认跳过公网请求。检测到 Python ≥ 3.8 和 openssl 命令时还会运行本地 TLS 集成测试。
ctest --test-dir build --output-on-failure
PI_LIVE_NET_TESTS=1 ./build/pi_tests --gtest_filter=CodingToolsTest.WebFetchLiveInternet
# ThreadSanitizer（可复用已下载的 googletest，见 docs/TECHNICAL.md §11）
cmake -S . -B build-tsan -G Ninja -DPI_SANITIZER=thread
cmake --build build-tsan && ./build-tsan/pi_tests

# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -G Ninja -DPI_SANITIZER=address -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan && ctest --test-dir build-asan --output-on-failure

# 修改文件的格式检查（脚本校验 clang-format 主版本为 18，不符直接报错）
python3 -m pip install clang-format==18.1.8
python3 scripts/check_format.py
```

测试对照 pi 的 vitest 套件：`sse_parser_test`、`transport_test`（本地 HTTP 服务器回放 SSE 帧）、`agent_loop_test`（脚本化 transport）、`session_test`/`compaction_test`/`skills_test`/`templates_test`、`subagent_tool_test`。

## 里程碑状态

M1 骨架+transport ✅ · M2 ai 层完整 ✅ · M3 agent 循环+工具 ✅ · M4 harness ✅ · M5 REPL 应用 ✅ · M6 子 agent+打磨 ✅

项目代码默认启用 `-Wall -Wextra -Wpedantic`；CI 使用 `-DPI_WARNINGS_AS_ERRORS=ON`。
`Result` 标记为 `[[nodiscard]]`，调用方必须检查失败结果。会话存储失败会向运行/UI 边界报告；
模型、thinking 与工具设置在持久化成功后才更新运行状态。

工具钩子的 `context` 为只读视图；后置钩子的 `content/details/isError/terminate` 使用
`std::optional` 表达字段覆盖，未设置表示保留原值。需要替换上下文时使用 `prepareNextTurn` 返回值。
