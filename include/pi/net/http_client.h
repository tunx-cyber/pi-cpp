#pragma once

#include <chrono>
#include <cstddef>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace pi::net
{

using ResponseCallback = std::function<void(int, const std::map<std::string, std::string>&)>;

struct HttpRequest
{
    std::string method = "GET";
    std::string url;
    std::map<std::string, std::string> headers;
    std::string body;
    std::chrono::milliseconds timeout{60000};  // 包括重定向，0 表示无总时限
    // 同步回调，只接收已去掉 HTTP 分块编码的正文。回调内可抛异常以中止请求。
    std::function<void(const char*, std::size_t)> on_chunk;
    bool collect_body = true;
    std::chrono::milliseconds connect_timeout{10000};
    // 对保留在内存中的正文（包括错误响应）按解压后的字节数计限。
    std::size_t max_body_bytes = 16 * 1024 * 1024;
    unsigned max_redirects = 0;
    bool allow_cross_origin_redirects = false;
    bool accept_compression = false;
    ResponseCallback on_response;  // 最终响应头解析完毕时调用，先于 on_chunk
};

struct HttpResponse
{
    long status_code = 0;
    std::map<std::string, std::string> headers;  // 响应头名称统一转为小写
    std::string body;                            // HTTP 错误保留正文，不交给流式回调
};

class HttpClient
{
   public:
    virtual ~HttpClient() = default;
    virtual HttpResponse request(const HttpRequest& request) = 0;
};

/** 按协议、主机和有效端口比较。任一 URL 解析失败时返回 false。 */
bool same_http_origin(std::string_view lhs, std::string_view rhs);

/** HTTP/1.1 over TCP or TLS. Transport failures throw std::runtime_error. */
std::unique_ptr<HttpClient> make_http_client(std::shared_ptr<std::atomic<bool>> abort = {});

}  // namespace pi::net
