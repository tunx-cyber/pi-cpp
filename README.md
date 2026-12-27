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

启动时优先沿用恢复会话里的模型或 `PI_MODEL`，跳过 `GET /models`。如果换了端点或密钥，旧模型不可用时请用 `/model` 重新选择。交互模式会显示实际使用的模型和端点。

没有指定模型时，REPL 立即显示输入框，在后台获取模型列表并优先选择第一个对话模型。此时可以输入消息，按 `Enter` 后会在模型就绪时自动发送。按 `Esc` 或继续编辑可以取消自动发送并保留草稿。单次命令和管道模式会等到选好模型再发送。

`/model` 与 `/thinking` 的切换写入当前会话的 JSONL，`--resume` 会恢复这两项设置。子 Agent 在执行时读取当前选择。启动默认值由环境变量决定。

请求链路：key 注入传输层后，发送时放入 HTTP 头 `Authorization: Bearer <key>`；context compaction 与子 agent 通过 `getApiKey` 回调按需获取；DeepSeek `web_search` 工具会同时发 `x-api-key` 与 `Authorization` 两个头（兼容官方端点与 Anthropic 兼容代理）。搜索优先使用 `DEEPSEEK_SEARCH_API_KEY`。搜索和对话端点协议、主机、端口全部相同时可沿用对话密钥。跨来源且未配置搜索密钥时，工具会在连接前返回错误。

REPL 命令：`/help /model /thinking /compact /clear /new /resume /sessions /image /tools /skills /memory /cost /context /quit`。

- `/sessions` 列出历史会话（序号 / 时间 / 首条消息预览 / 消息数，标出当前会话）；流式扫描元数据，不把整份会话读进内存
- `/resume` 恢复最近会话；`/resume <序号>` 或 `/resume <id 前缀>` 恢复到指定会话（类似 `claude --resume`）
- `/model` 在后台刷新列表，已有请求时复用。用 ↑/↓ 选择、Enter 确认、Esc 取消。`/model <id>` 直接切换内置或已缓存的模型，其他 id 在后台验证。`Ctrl+P` 使用缓存循环切换，首次没有列表时按需获取。
- `/thinking` 无参时同样用 ↑/↓ 选择（off/minimal/low/medium/high/xhigh），`/thinking <级别>` 直接设置；不做模型能力预校验，真实请求失败会把错误显示出来
- 自动获取模型失败时，REPL 会保留待发消息，可用 `/model` 重试或用 `/model <id>` 指定模型。
- 端点只返回模型 id：`deepseek-*` 等远端 id 会自动继承同族模型的能力（reasoning / thinking 映射 / 上下文窗口），因此 `/thinking` 对这类模型仍可用（off/high/xhigh）
- `/cost` 显示当前会话、最近一次调用与进程累计的 input / output / cacheRead / cacheWrite / total token 数。单价无法确定，因此只记录 token，不显示金额
- `/image <路径>` 在后台读取、处理图片并发送请求。等待时可以编辑草稿，Esc 取消。仅接收普通文件，文件大小上限 5 MiB
- `/context` 显示上下文用量与模型上限占比。以最近有效的模型用量为基准，新增消息按 UTF-8 文本每 4 字节约 1 token、每张图片约 1200 tokens 估算。没有有效用量时逐条估算
- `/compact` 手动压缩上下文（worker 线程执行，压缩期间 Esc 可取消）；**不再自动压缩**，长会话由 `/context` 观察、需要时手动压缩
- 启动默认**新会话**；`--resume [id]` 或 `/resume` 恢复历史，恢复后会回放完整对话
- 主题：`PI_THEME=default|mono`（或 `NO_COLOR=1` 强制无颜色）

- 交互模式下，输入区固定在终端底部。回复和工具输出在上方滚动，多行输入向上展开。
- 输入 `/` 唤起命令菜单（实时过滤）：`↑`/`↓` 选择、`Tab` 补全、`Enter` 执行
- 输入：`Enter`=提交，`Shift+Enter`/`Ctrl+J`/`Option+Enter`=换行（多行输入；Shift+Enter 需终端支持 CSI-u/kitty 键盘协议：iTerm2/kitty/WezTerm）
- 回复过程中可以继续编辑下一条消息。按 `Enter` 排队发送，按 `Esc` 中止当前回复，按 `Ctrl+C` 确认退出，按 `Ctrl+L` 重绘。
- 编码工具默认启用：read / bash / edit / write / grep / find / ls / web_fetch / web_search + subagent（子 agent 嵌套），`/tools` 可重新加载。web_search 走 DeepSeek Anthropic 兼容 Messages API 的联网工具（服务端声明 `deepseek_web_search`，关闭思考 = 普通联网搜索，由服务端检索并返回 `web_search_tool_result`），密钥配置见上表。**注意：bash 工具无人工确认审批**，agent 会自主执行 shell 命令，仅建议个人终端使用
- skills：`~/.pi-cpp/skills/**/SKILL.md` 启动时加载并写入 system prompt（模型按 location 自行读取）；`/skills` 查看清单
- 会话保存在 `~/.pi-cpp/agent/sessions/<cwd>/<ts>_<id>.jsonl`（pi 兼容 version-3 格式），重启后 `/resume` 恢复
- 用户模板：`~/.pi-cpp/templates/<name>.md` → `/<name> 参数`（支持 `$1`/`$@`/`${@:N:L}`）

## 架构

模型请求沿 `app → harness → agent → ai → net` 传递。`app` 组装工具，`agent` 通过 `AgentTool::execute` 执行工具。联网工具和模型请求共用 `net`。各模块的头文件位于 `include/pi/`，实现位于 `src/`，详见[技术文档](docs/TECHNICAL.md)。

| 模块 | 主要职责 | CMake 目标 |
|---|---|---|
| `net/` | POSIX socket、OpenSSL TLS、HTTP/1.1、代理和流式回调 | `pi_net` |
| `ai/` | 模型列表、OpenAI 请求映射、SSE 解析与事件转换 | `pi_core` |
| `agent/` | 对话循环、工具参数校验、批次执行和子 Agent | `pi_core` |
| `harness/` | JSONL 会话与编解码、压缩、技能、模板和 POSIX 环境 | `pi_core` |
| `tools/` | 工作区路径、文件操作、Shell、网页抓取和搜索 | `pi_tools` |
| `app/` | 配置、会话入口、图片、命令、终端输入与渲染 | `pi_app` |
| `util/` | `Result`、文件描述符和作用域清理 | 仅头文件 |

`picpp` 和 `pi_tests` 链接同一份 `pi_app`。工具批次最多创建 8 个工作线程。执行器在对话线程派发事件，按模型调用顺序返回结果。REPL 通过队列和管道通知主线程刷新终端。

## 测试

```bash
# 默认跳过公网请求。Python ≥ 3.8 可运行伪终端测试，另有 openssl 命令时还会运行本地 TLS 测试。
ctest --test-dir build --output-on-failure
PI_LIVE_NET_TESTS=1 ./build/pi_tests --gtest_filter=WebToolsTest.WebFetchLiveInternet
# ThreadSanitizer（可复用已下载的 googletest，见 docs/TECHNICAL.md §11）
cmake -S . -B build-tsan -G Ninja -DPI_SANITIZER=thread
cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure

# AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -G Ninja -DPI_SANITIZER=address -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan && ctest --test-dir build-asan --output-on-failure

# 修改文件的格式检查（脚本校验 clang-format 主版本为 18，不符直接报错）
python3 -m pip install clang-format==18.1.8
python3 scripts/check_format.py
```

可用 `ctest --test-dir build -R pi_repl_test --output-on-failure` 单独验证交互。测试在临时目录中启动回环服务，覆盖键盘输入、模型切换、工具调用、流式输出和退出时的终端恢复。

## 里程碑状态

M1 骨架+transport ✅ · M2 ai 层完整 ✅ · M3 agent 循环+工具 ✅ · M4 harness ✅ · M5 REPL 应用 ✅ · M6 子 agent+打磨 ✅

项目代码默认启用 `-Wall -Wextra -Wpedantic`；CI 使用 `-DPI_WARNINGS_AS_ERRORS=ON`。
`Result` 标记为 `[[nodiscard]]`，调用方必须检查失败结果。会话存储失败会向运行/UI 边界报告；
模型、thinking 与工具设置在持久化成功后才更新运行状态。

工具钩子的 `context` 为只读视图；后置钩子的 `content/details/isError/terminate` 使用
`std::optional` 表达字段覆盖，未设置表示保留原值。需要替换上下文时使用 `prepareNextTurn` 返回值。
