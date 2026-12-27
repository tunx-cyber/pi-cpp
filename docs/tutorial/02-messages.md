# 第 2 章　把一句话放进内存

[教程首页](../TUTORIAL.md)

**目标**　弄清 `read` 和 `你好` 进了哪个对象，分别占几个字节。只需编译一个小文件，不用启动网络服务。

## 从电信号到字符串

计算机用两种状态表示 0 和 1。一个二进制位叫 bit，项目运行的平台上 8 位组成一个字节（byte）。一个字节有 256 种取值。十六进制每一位表示 4 个二进制位，所以写两个十六进制数字正好表示一个字节。例如英文字母 `A` 对应 65，也写作 `0x41`。

把字节解释成文字需要双方约定编码。Unicode 给字符分配编号，UTF-8 用 1 到 4 个字节编码一个 Unicode 码点。常见英文字母占 1 字节，`你` 编成 `E4 BD A0`。在项目常用的 UTF-8 环境里，`std::string` 保存这些字节，`size()` 给出字节数。

| 文本 | UTF-8 字节数 | 码点数 | 常见终端列宽 |
|---|---:|---:|---:|
| `read` | 4 | 4 | 4 |
| `你好` | 6 | 2 | 4 |
| `A你` | 4 | 2 | 3 |

带组合音标或连接符的表情可能由多个码点组成，看起来只有一个字符。屏幕列数还受终端和字体影响。第 5 章用列宽计算光标，第 8 章用字节数计算报文长度。

## 生成第一条项目消息

保存为 `build/lesson/message.cpp`。如果跳过了第 1 章，先运行 `mkdir -p build/lesson`。

```cpp
#include <iostream>
#include <string>
#include <vector>
#include "pi/ai/types.h"

int main()
{
    std::vector<pi::Message> history;
    history.push_back(pi::Message::user("read"));
    history.push_back(pi::Message::user("你好", 42));

    for (const auto& message : history)
    {
        const std::string text = message.text_content();
        std::cout << pi::to_string(message.role) << ' '
                  << text << ' ' << text.size() << ' '
                  << message.timestamp << '\n';
    }
}
```

```bash
c++ -std=c++17 -Iinclude -Ithird_party/nlohmann_json build/lesson/message.cpp -o build/lesson/message
./build/lesson/message
```

```text
user read 4 0
user 你好 6 42
```

`-Iinclude` 让编译器能从 `include/` 找到 [pi/ai/types.h](../../include/pi/ai/types.h)，第二个 `-I` 让它找到头文件依赖的 JSON 库。这个例子所用函数的定义都在头文件中。`main` 执行到末尾会隐含返回 0。

## 照着内存里的关系读代码

```text
history                       一个可增长的序列
  [0] Message                 role = User，timestamp = 0
        content[0]            type = Text，text = "read"
  [1] Message                 role = User，timestamp = 42
        content[0]            type = Text，text = "你好"
```

这是对象之间的逻辑关系。`std::vector<T>` 是模板，把 `T` 换成元素类型就得到具体的容器，例如 `std::vector<pi::Message>`。从 0 开始编号，`history[0]` 表示第一项。`push_back` 在末尾加一个元素。空容器不能取 `back()`。下标越界使用 `[]` 会导致未定义行为，调试时可以用 `at()`，越界会抛出异常。

`struct` 把相关成员放在一起。`Message` 有身份 `role`、时间戳 `timestamp` 和一组内容块 `content`。`enum class Role` 限定身份选项，`Role::User` 是用户，`Assistant` 是助手，`ToolResult` 是工具结果。每个 `ContentBlock` 用 `BlockType` 指明该读文本、思考、图片还是工具调用的字段。比如文本看 `text`，图片看 `data` 和 `mimeType`。

在头文件搜索 `static Message user`，跟着原实现走。

```cpp
static Message user(std::string text, int64_t timestamp = 0)
{
    Message m;
    m.role = Role::User;
    m.timestamp = timestamp;
    m.content.push_back(ContentBlock{});
    m.content.back().type = BlockType::Text;
    m.content.back().text = std::move(text);
    return m;
}
```

- `static` 成员函数可以直接通过类型名 `Message::user` 调用。`Message` 是返回类型，`text` 和 `timestamp` 是参数。传一个参数时，第二个参数默认取 0。这里的 42 是演示用的 Unix 时间毫秒数。
- `Message m;` 按类型定义创建局部对象，`.` 访问对象成员。`=` 是赋值。`ContentBlock{}` 创建一个按默认值初始化的块。先加入，才能用 `back()` 找到它。
- `std::move(text)` 允许目标字符串接手这个局部参数的资源。`return m;` 按值返回，编译器通常能直接在结果位置构造 `m`。下一章会用文件描述符演示接手资源的含义。
- 相比之下，`message.text_content()` 需要具体对象。它遍历所有块，用 `if (block.type == BlockType::Text)` 筛选，再用 `out += block.text` 拼接。单独的思考块不会被拼进去。

## 读懂常见写法

`for (const auto& message : history)` 是范围循环，每次取一个元素。`auto` 让编译器推导类型，`&` 表示引用已有元素，`const` 表示不能经这个名字修改元素。此处等价于把 `auto` 换成 `pi::Message`。写成 `auto message` 就会复制元素。成员函数末尾的 `const` 表示它可以在只读对象上调用，通常用于查询。

| 表达式 | 读法 | 在项目中找例子 |
|---|---|---|
| `int i = 0`、`++i` | 有符号整数，先加一 | [入口](../../apps/repl/main.cpp) 的参数循环 |
| `bool`、`!a`、`a && b`、`a \|\| b` | 真或假、取反、且、或。左边已决定结果时跳过右边 | `i + 1 < argc` 先确保下一个参数存在 |
| `==`、`!=`、`<`、`>=` | 相等、不等、小于、大于等于 | 判断消息类型、数组边界 |
| `condition ? a : b` | 条件为真取 `a`，否则取 `b` | 入口选择是否使用单色主题 |
| `int64_t`、`std::size_t` | 64 位有符号整数、表示大小的无符号整数类型 | 时间戳、容器长度 |
| `double`、`static_cast<double>(n)` | 浮点数、显式转换 | 用除法计算比例，整数 `3 / 2` 得 1，`3.0 / 2` 得 1.5 |
| `switch`、`case`、`return` | 根据值选分支，并返回结果 | 同一头文件的多个 `to_string` 靠参数类型区分，叫函数重载 |

无符号的零减一会绕回很大的值。处理空行时先判断 `empty()` 再计算 `size() - 1`。字符串的 `find` 找不到时返回特殊值 `std::string::npos`，先检查它再用 `substr(起点, 长度)` 截取。

## 为什么有这么多容器

把记录数记作 n。`O(1)` 表示操作次数有常数上界，`O(n)` 表示工作量可能随记录数线性增长，`O(log n)` 常见于逐步缩小查找范围。这个记号描述增长趋势，无法直接给出毫秒数。

| 容器或算法 | 适合的任务 |
|---|---|
| `std::array<T, N>`、`char buf[4096]` | 长度固定的缓冲区。前者自带 `size()` 等方法 |
| `vector` | 元素连续存放，按下标访问 O(1)，尾部添加均摊 O(1)。扩容时可能移动所有元素 |
| `deque` | 双端队列，两端增删方便，适合先到先取的事件 |
| `map<K,V>`、`set<T>` | 按键排序的映射和去重集合，查找通常 O(log n)。`map[key]` 在键缺失时插入默认值 |
| `unordered_set` | 用哈希值定位元素，平均查找 O(1)，不依赖遍历顺序 |
| `std::find`、`std::sort` | 在 `[begin(), end())` 里查找、排序。迭代器类似位置标记，`end()` 在末元素之后，不能读取它 |

在 [模型信息](../../include/pi/ai/types.h) 中找到 `thinkingLevelMap`，从外往里读 `std::map<ThinkingLevel, std::optional<std::string>>`。键是枚举，值是可能缺席的字符串。于是“键不存在”“有键但没有值”“有键且有字符串”可以分别表示。

**自测**　给第二条消息再追加一个空的 `ContentBlock`，把它的 `type` 改成 `Thinking`，把 `thinking` 设为 `"abc"`。在循环前做，预测输出，再编译验证。

<details><summary>参考改法和结果</summary>

```cpp
pi::ContentBlock extra;
extra.type = pi::BlockType::Thinking;
extra.thinking = "abc";
history.at(1).content.push_back(extra);
```

第二条消息有两个块，`text_content()` 仍只返回 `你好`，字节数仍然是 6。

</details>

---

上一章 [从一行 C++ 到可执行文件](01-build.md)　·　下一章 [谁负责释放资源](03-lifetime.md)
