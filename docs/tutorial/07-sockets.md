# 第 7 章　从网址到一条安全连接

[教程首页](../TUTORIAL.md)

**目标**　从 `https://example.com/v1/models` 推导连接目标、经过的协议和等待的系统调用。这个网址只是纸上例子，无需访问它。

## 每一层负责什么

两台电脑交换数据时，需要约定地址、传输和消息格式。协议就是通信双方遵守的规则。可以从上往下看一次发送，从下往上看一次接收。

| 层次 | 这一次交谈中的问题 | 谁负责 |
|---|---|---|
| 应用层 | 想查询什么，回答有哪些字段 | HTTP、JSON、SSE 和客户端 |
| 安全连接 | 如何确认服务端身份、保护传输内容 | HTTPS 使用的 TLS，项目通过 OpenSSL 调用 |
| 传输层 | 字节如何按顺序可靠到达哪个服务 | TCP 和端口 |
| 网络层 | 怎样找到目标主机，跨网络转发 | IP、路由器和操作系统 |
| 链路 | 同一段网络上的设备如何传帧 | 例如以太网、Wi-Fi 和网卡驱动 |

实际传输时，上层数据在下层加上相应的头等信息，接收方逐层解释。普通应用通过操作系统的 socket 接口使用 TCP。首页脚本用明文 HTTP 和回环地址，数据仍经过本机 TCP/IP 协议栈，无需外部网卡或互联网，也没有 TLS 握手。

## 1. 拆开 URL 并找到主机

```text
https://example.com:443/v1/models?limit=2
└─┬─┘   └────┬────┘ └┬┘└────────┬───────┘
 协议        主机     端口       路径与查询串
```

IP 地址标识网络接口等可寻址目标，端口是主机上区分服务的数字。HTTP 和 HTTPS 省略端口时通常分别使用 80 和 443。IPv4 例子是 `127.0.0.1`，IPv6 回环地址是 `::1`，在 URL 中用方括号消除冒号歧义，如 `http://[::1]:8000/`。服务端先绑定本地地址和端口，监听并接受连接。实验脚本绑定端口 0，让系统挑一个空闲端口，再把实际值写进客户端环境变量。

域名需要转换成地址。系统可能查本地配置、缓存或向 DNS 服务查询。在 [Socket 构造函数](../../src/net/socket.cpp) 依次找到下列调用。

1. `inet_pton` 判断字符串是否已经是数字 IP。`getaddrinfo` 用 `AF_UNSPEC` 接受 IPv4 和 IPv6，用 `SOCK_STREAM` 请求流式套接字的地址信息。候选地址可能有多个。
2. 数字地址直接处理。域名解析可能阻塞，系统接口缺少可移植的超时参数。程序用 `std::packaged_task` 把解析函数和结果关联起来，工作线程执行任务，调用者从 `future` 等待结果。`[host, port]` 捕获副本，避免调用者离开后地址失效。
3. 等待方分段检查截止时间和取消标记。正常完成就 `join` 并用 `get` 取得结果或异常。超时或取消时 `detach` 让解析线程自行结束，系统解析本身可能还在进行。实现限制同时进行的解析数量，超过 16 会报错。
4. 返回的是由 `ai_next` 串起来的地址链表。`unique_ptr<addrinfo, decltype(&freeaddrinfo)>` 指定专用删除器。`decltype` 让编译器推导释放函数指针的类型。离开作用域时调用 `freeaddrinfo` 释放整条链表。

### 动手把地址转换一次

保存为 `build/lesson/address.cpp`。练习沿用项目中的 `getaddrinfo` 和智能指针，再用 `getnameinfo` 把结果转回可打印的数字。这里另外指定 `AI_NUMERICHOST`，明确要求主机是数字地址。即使没有服务监听 8000 端口也能运行。

```cpp
#include <sys/socket.h>
#include <netdb.h>
#include <iostream>
#include <memory>

int main()
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    addrinfo* first = nullptr;
    const int error = getaddrinfo("127.0.0.1", "8000", &hints, &first);
    if (error != 0)
    {
        std::cerr << gai_strerror(error) << '\n';
        return 1;
    }
    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> list(first, freeaddrinfo);
    for (auto* p = list.get(); p; p = p->ai_next)
    {
        char host[128]{};
        char port[16]{};
        if (getnameinfo(p->ai_addr, p->ai_addrlen, host, sizeof(host), port,
                        sizeof(port), NI_NUMERICHOST | NI_NUMERICSERV) != 0)
            return 2;
        std::cout << host << ' ' << port << '\n';
    }
}
```

```bash
c++ -std=c++17 build/lesson/address.cpp -o build/lesson/address
./build/lesson/address
```

应当能看到 `127.0.0.1 8000`。`first` 是指向首个地址节点的指针。传入 `&first`，函数才能把新指针写回调用者的变量。每个节点都有地址 `ai_addr` 和长度 `ai_addrlen`，下一步可以直接交给 `connect`。地址结构里端口使用网络字节序，即高位字节在前。让系统函数做转换，可以少处理不同机器的字节顺序差异。

把地址改成 `"localhost"`，保留 `AI_NUMERICHOST` 再编译运行。程序应报告地址解析错误，因为这次限定只能接受数字。这个实验只准备和查看地址，无法判断该端口是否有服务可用。

## 2. 建立 TCP 连接

服务端等待连接，客户端调用 `socket` 得到描述符，再 `connect` 到候选地址。建立 TCP 连接通常有三次握手。`SYN` 用来同步初始序号，`ACK` 表示确认。下面画的是直连的正常路径。

```text
客户端                                         服务端
  | ---------------- SYN --------------------> |
  | <--------------- SYN + ACK --------------- |
  | ---------------- ACK --------------------> |
  | <========== 有序、双向的字节流 ===========> |
```

内核管理序号、确认、重传、流量控制和拥塞控制。接收端来不及处理时，接收窗口会限制发送方继续发送。网络拥挤时，发送端也要调节在途数据量。可靠传输仍可能因断网或超时失败。一次成功的 `send` 只说明相应字节被本机发送路径接受，服务端应用是否处理成功还要看响应。

本项目按顺序尝试可用地址。给描述符设置 `O_NONBLOCK` 后，`connect` 可能返回 `-1` 且 `errno == EINPROGRESS`，表示仍在建立连接。代码用 `poll` 等到可写，再用 `getsockopt(..., SO_ERROR, ...)` 检查结果。失败也能唤醒等待，只有错误码为零才确认成功。`FD_CLOEXEC` 防止这个连接被后来启动的其他程序无意继承。

## 3. 建立 TLS 会话

当 URL 是 HTTPS，程序在 TCP 上再运行 TLS 握手。客户端和服务端协商协议及会话密钥，服务端提供证书，客户端验证证书链和目标身份。握手完成后，应用数据以受保护的记录传输。

在 [socket.cpp 的 TLS 初始化和 start_tls](../../src/net/socket.cpp) 找到这些动作。

| 代码 | 含义 |
|---|---|
| `SSL_CTX_set_min_proto_version` | 最低 TLS 1.2 |
| `SSL_CTX_set_default_verify_paths`、`SSL_VERIFY_PEER` | 使用信任库并验证对端证书链 |
| `SSL_set_tlsext_host_name` | 域名连接时发送 SNI，帮助同一地址上的服务选择证书 |
| `SSL_set1_host` | 检查证书对应的域名。数字 IP 路径改用 IP 地址校验 |
| `SSL_connect` | 推进握手。遇到 `WANT_READ` 或 `WANT_WRITE` 就等需要的方向就绪再试 |

一张证书可能通过信任链检查，却没有包含正在访问的主机名。两个检查都需要做。[TLS 集成测试](../../tests/net/tls_test.py) 在本机临时生成证书来测试这条路径。实验脚本使用的明文 HTTP 仅适合本机假数据，真实密钥不应出现在样例、截图或调试日志里。

## 4. 收发字节并在合适的时候停止等待

设客户端要发送 1000 字节，第一次调用 `send` 返回 600。接下来应从偏移 600 处继续发 400 字节。看 `Socket::write_all` 中 `remove_prefix` 的用法。相反，两次发送也可能被一次读取拿到。**TCP 保留字节顺序，应用需要自己划分消息。**

| 读写结果 | 程序应怎样处理 |
|---|---|
| 正数 | 本次实际完成的字节数，向前移动相应长度 |
| 普通 `recv` 在请求非零长度时返回 0 | 对端有序结束发送，检查 HTTP 正文是否已经收齐 |
| `EAGAIN` 或 `EWOULDBLOCK` | 当前无法继续，等可读或可写 |
| `EINTR` | 系统调用被信号打断，重新检查后再试 |
| 对端已关闭仍写入 | 可能收到 `SIGPIPE`。代码针对不同平台抑制它，按错误路径收尾 |

超时按单调时钟 `steady_clock` 的截止点判断，避免调整系统日历时间影响计时。`50ms` 这样的字面量来自 `std::chrono`。等待时分段检查取消，50 毫秒是检查间隔的量级，实际退出还受调度、正在执行的操作等影响。

[HTTP 客户端](../../src/net/http_client.cpp) 在建连时使用总截止时间和连接截止时间中较早的一个，代理隧道和 TLS 都使用这一阶段的预算。之后切回总截止时间。请求结束时描述符随 RAII 对象释放，当前请求头写有 `Connection: close`，多轮请求可能重复支付建连成本。

## 5. 配置了代理会走哪里

进程里的 `http_proxy`、`https_proxy`、`all_proxy` 和 `no_proxy` 等变量能改变第一跳。项目支持无认证的 HTTP 代理，回环目标直连。普通 HTTP 代理请求可携带完整 URL。HTTPS 走下面的顺序。

```text
客户端 ──TCP──→ HTTP 代理
客户端 ──CONNECT example.com:443──→ 代理 ──建立连接──→ 目标
客户端 ←──成功响应── 代理
客户端 ←──────── 通过隧道同目标进行 TLS 握手、收发 HTTP ────────→ 目标
```

这时首先解析并连接的是代理主机，TLS 仍然检查目标的身份。`CONNECT` 失败时要先定位代理路径。

**纸上排错**　能解析出地址、TCP 已连上、证书主机名检查失败。有没有可能已经收到了目标模型的 HTTP 401？

<details><summary>核对答案</summary>

在这里的 HTTPS 请求顺序下没有。握手失败就无法继续发送模型请求。401 属于下一层的 HTTP 响应，要先建立好安全连接才可能收到。

</details>

---

上一章 [等待模型时还能打字](06-concurrency.md)　·　下一章 [从 HTTP 字节到屏幕上的字](08-streaming.md)
