#include "pi/net/http_client.h"

#include <arpa/inet.h>
#ifdef PI_HAVE_ZLIB
#include <zlib.h>
#endif

#include <charconv>
#include <cstdint>
#include <cstdlib>

#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "pi/net/socket.h"

namespace pi::net
{
namespace
{
using Clock = std::chrono::steady_clock;
using Headers = std::map<std::string, std::string>;
constexpr std::size_t kHeaderLimit = 64 * 1024;
constexpr std::size_t kLineLimit = 8192;

std::string lower(std::string_view value)
{
    std::string out(value);
    for (auto& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 'a' - 'A');
    return out;
}

std::string_view trim(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

bool valid_token(std::string_view text)
{
    constexpr std::string_view allowed =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_`|~";
    return !text.empty() && text.find_first_not_of(allowed) == std::string_view::npos;
}

void validate_field(std::string_view name, std::string_view value)
{
    if (!valid_token(name) || std::any_of(value.begin(), value.end(), [](unsigned char c)
                                          { return (c < 32 && c != '\t') || c == 127; }))
        throw std::runtime_error("Invalid HTTP header");
}

std::size_t parse_number(std::string_view text, int base, const char* error)
{
    if (text.empty()) throw std::runtime_error(error);
    std::size_t n = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, n, base);
    if (parsed.ec != std::errc{} || parsed.ptr != end) throw std::runtime_error(error);
    return n;
}

struct Url
{
    bool tls = false;
    std::string host;
    uint16_t port = 0;
    std::string target;

    std::string authority(bool with_port = false) const
    {
        auto value = host.find(':') == std::string::npos ? host : "[" + host + "]";
        if (with_port || port != (tls ? 443 : 80)) value += ":" + std::to_string(port);
        return value;
    }

    bool same_origin(const Url& other) const
    {
        return tls == other.tls && host == other.host && port == other.port;
    }
};

void validate_url(std::string_view value)
{
    if (value.size() > kLineLimit || std::any_of(value.begin(), value.end(), [](unsigned char c)
                                                 { return c <= 32 || c == 127 || c == '\\'; }))
        throw std::runtime_error("Invalid HTTP URL");
}

Url parse_url(std::string_view value)
{
    validate_url(value);
    const auto delim = value.find("://");
    const auto scheme = lower(value.substr(0, delim));
    if (delim == std::string_view::npos || (scheme != "http" && scheme != "https"))
        throw std::runtime_error("only http/https URLs are supported");

    Url url;
    url.tls = scheme == "https";
    url.port = url.tls ? 443 : 80;
    value.remove_prefix(delim + 3);
    value = value.substr(0, value.find('#'));
    auto authority = value.substr(0, value.find_first_of("/?"));
    value.remove_prefix(authority.size());
    if (authority.empty() || authority.find('@') != std::string_view::npos)
        throw std::runtime_error("Invalid HTTP authority");
    if (authority.front() == '[')
    {
        const auto end = authority.find(']');
        if (end == std::string_view::npos) throw std::runtime_error("Invalid IPv6 URL");
        url.host = lower(authority.substr(1, end - 1));
        in6_addr ip{};
        if (inet_pton(AF_INET6, url.host.c_str(), &ip) != 1)
            throw std::runtime_error("Invalid IPv6 address");
        authority.remove_prefix(end + 1);
    }
    else
    {
        const auto host = authority.substr(0, authority.find(':'));
        if (host.empty() || host.front() == '.' ||
            host.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") !=
                std::string_view::npos)
            throw std::runtime_error("Invalid HTTP hostname");
        url.host = lower(host);
        authority.remove_prefix(host.size());
    }
    if (!authority.empty())
    {
        if (authority.front() != ':') throw std::runtime_error("Invalid HTTP authority");
        const auto port = parse_number(authority.substr(1), 10, "Invalid HTTP port");
        if (!port || port > 65535) throw std::runtime_error("Invalid HTTP port");
        url.port = static_cast<uint16_t>(port);
    }
    if (value.empty() || value.front() == '?') url.target = "/";
    url.target += value;
    return url;
}

Url redirect_url(const Url& base, std::string_view location)
{
    validate_url(location);
    location = location.substr(0, location.find('#'));
    if (location.substr(0, 2) == "//")
        return parse_url((base.tls ? "https:" : "http:") + std::string(location));
    if (location.find(':') < location.find_first_of("/?")) return parse_url(location);

    Url next = base;
    if (location.empty()) return next;
    auto path = base.target.substr(0, base.target.find('?'));
    if (location.front() == '?')
    {
        next.target = path + std::string(location);
        validate_url(next.target);
        return next;
    }
    if (location.front() == '/')
        path.clear();
    else
        path.resize(path.rfind('/') + 1);
    path += location.substr(0, location.find('?'));

    // 相对路径按目录合并。查询串中的 /、.. 和编码过的路径段保持原样。
    std::vector<std::string_view> segments;
    std::string_view rest(path);
    rest.remove_prefix(1);
    for (;;)
    {
        const auto slash = rest.find('/');
        const auto part = rest.substr(0, slash);
        if (part == "..")
        {
            if (!segments.empty()) segments.pop_back();
        }
        else if (part != ".")
            segments.push_back(part);
        if (slash == std::string_view::npos)
        {
            if (part == "." || part == "..") segments.emplace_back();
            break;
        }
        rest.remove_prefix(slash + 1);
    }
    next.target.clear();
    for (const auto part : segments)
    {
        next.target += '/';
        next.target += part;
    }
    if (const auto query = location.find('?'); query != std::string_view::npos)
        next.target += location.substr(query);
    validate_url(next.target);
    return next;
}

const char* env_value(const char* name)
{
    const auto* value = std::getenv(name);
    return value && *value ? value : nullptr;
}

bool bypass_proxy(const Url& url)
{
    if (url.host == "localhost" || url.host == "::1") return true;
    in_addr ip{};
    if (inet_pton(AF_INET, url.host.c_str(), &ip) == 1 && (ntohl(ip.s_addr) >> 24) == 127)
        return true;

    const auto* list = env_value("no_proxy");
    if (!list) list = env_value("NO_PROXY");
    if (!list) return false;
    std::string_view remaining(list);
    while (!remaining.empty())
    {
        const auto comma = remaining.find(',');
        auto entry = trim(remaining.substr(0, comma));
        remaining.remove_prefix(comma == std::string_view::npos ? remaining.size() : comma + 1);
        if (entry == "*") return true;
        if (!entry.empty() && entry.front() == '.') entry.remove_prefix(1);
        if (entry.empty()) continue;
        const auto name = lower(entry);
        if (name == url.host || name == url.authority(true) || name == url.authority()) return true;
        if (url.host.size() > name.size() && url.host[url.host.size() - name.size() - 1] == '.' &&
            url.host.compare(url.host.size() - name.size(), name.size(), name) == 0)
            return true;
    }
    return false;
}

std::optional<Url> proxy_for(const Url& url)
{
    if (bypass_proxy(url)) return std::nullopt;
    const auto* value = env_value(url.tls ? "https_proxy" : "http_proxy");
    if (!value && (url.tls || !env_value("REQUEST_METHOD")))
        value = env_value(url.tls ? "HTTPS_PROXY" : "HTTP_PROXY");
    if (!value) value = env_value("all_proxy");
    if (!value) value = env_value("ALL_PROXY");
    if (!value) return std::nullopt;
    std::string address(value);
    if (address.find("://") == std::string::npos) address = "http://" + address;
    auto proxy = parse_url(address);
    if (proxy.tls || proxy.target != "/")
        throw std::runtime_error("Only HTTP proxies are supported");
    return proxy;
}

std::string request_head(const HttpRequest& request, const Url& url, bool via_proxy,
                         const std::string& method, bool forward_headers)
{
    if (method != "GET" && method != "HEAD" && method != "POST")
        throw std::runtime_error("Unsupported HTTP method");
    const bool send_body = method == "POST";
    std::string target = via_proxy ? "http://" + url.authority() + url.target : url.target;
    std::string head = method + " " + target + " HTTP/1.1\r\nHost: " + url.authority() +
                       "\r\nConnection: close\r\n";
    for (const auto& [name, value] : request.headers)
    {
        validate_field(name, value);
        const auto key = lower(name);
        // 重定向到其他来源时只携带公开的内容协商头，防止自定义认证头外泄。
        if (!forward_headers && key != "user-agent" && key != "accept") continue;
        if (key == "content-type" && !send_body) continue;
        if (key == "host" || key == "connection" || key == "content-length" ||
            key == "transfer-encoding" || key == "proxy-authorization" || key == "accept-encoding")
            throw std::runtime_error("Reserved HTTP header");
        head += name + ": " + value + "\r\n";
    }
#ifdef PI_HAVE_ZLIB
    if (request.accept_compression)
        head += "Accept-Encoding: gzip, deflate\r\n";
    else
#endif
        head += "Accept-Encoding: identity\r\n";
    if (send_body) head += "Content-Length: " + std::to_string(request.body.size()) + "\r\n";
    head += "\r\n";
    if (head.size() > kHeaderLimit) throw std::runtime_error("Request headers too large");
    return head;
}

// 同一读缓冲区跨过状态行、响应头和正文，保留一次 recv 中提前到达的正文。
class Reader
{
   public:
    explicit Reader(Socket& socket) : socket_(socket) {}

    HttpResponse read_head()
    {
        std::size_t budget = kHeaderLimit;
        for (;;)
        {
            HttpResponse response;
            const auto status = line(budget);
            if (status.size() < 12 ||
                (status.compare(0, 9, "HTTP/1.1 ") != 0 &&
                 status.compare(0, 9, "HTTP/1.0 ") != 0) ||
                (status.size() > 12 && status[12] != ' '))
                throw std::runtime_error("Invalid HTTP status line");
            response.status_code = static_cast<long>(
                parse_number(std::string_view(status).substr(9, 3), 10, "Invalid HTTP status"));
            if (response.status_code < 100 || response.status_code > 599 ||
                response.status_code == 101)
                throw std::runtime_error("Unsupported HTTP status");

            read_fields(response.headers, budget);
            if (response.status_code >= 200) return response;
            // 100 Continue、103 Early Hints 等临时响应后还有最终响应。
        }
    }

    template <typename Sink>
    void read_body(const Headers& headers, Sink& sink)
    {
        const auto encoding = headers.find("transfer-encoding");
        const auto length = headers.find("content-length");
        if (encoding != headers.end())
        {
            if (length != headers.end()) throw std::runtime_error("Ambiguous HTTP body length");
            if (lower(encoding->second) != "chunked")
                throw std::runtime_error("Unsupported HTTP transfer encoding");
            for (;;)
            {
                std::size_t budget = kLineLimit;
                const auto chunk = line(budget);
                const auto size =
                    parse_number(trim(std::string_view(chunk).substr(0, chunk.find(';'))), 16,
                                 "Invalid HTTP chunk size");
                if (size == 0)
                {
                    Headers trailers;
                    budget = kHeaderLimit;
                    read_fields(trailers, budget);
                    return;
                }
                read_exact(size, sink);
                budget = 2;
                if (!line(budget).empty()) throw std::runtime_error("Invalid HTTP chunk delimiter");
            }
        }
        if (length != headers.end())
        {
            read_exact(parse_number(length->second, 10, "Invalid HTTP Content-Length"), sink);
            return;
        }

        while (fill())
        {
            sink(pending_);
            pending_ = {};
        }
    }

   private:
    Socket& socket_;
    std::array<char, 16384> buffer_{};
    std::string_view pending_;

    bool fill()
    {
        if (pending_.empty())
            pending_ = {buffer_.data(), socket_.read(buffer_.data(), buffer_.size())};
        return !pending_.empty();
    }

    std::string line(std::size_t& budget)
    {
        std::string text;
        for (;;)
        {
            if (!fill()) throw std::runtime_error("Incomplete HTTP line");
            const auto newline = pending_.find('\n');
            const auto count = newline == std::string_view::npos ? pending_.size() : newline + 1;
            if (count > budget || text.size() + count > kLineLimit)
                throw std::runtime_error("HTTP headers or line too large");
            budget -= count;
            text += pending_.substr(0, count);
            pending_.remove_prefix(count);
            if (newline != std::string_view::npos) break;
        }
        if (text.size() < 2 || text[text.size() - 2] != '\r')
            throw std::runtime_error("Invalid HTTP line ending");
        text.resize(text.size() - 2);
        return text;
    }

    void read_fields(Headers& headers, std::size_t& budget)
    {
        for (;;)
        {
            const auto field = line(budget);
            if (field.empty()) return;
            const auto colon = field.find(':');
            if (colon == std::string::npos) throw std::runtime_error("Invalid HTTP header");
            auto name = lower(std::string_view(field).substr(0, colon));
            const auto value = trim(std::string_view(field).substr(colon + 1));
            validate_field(name, value);
            if (!headers.emplace(name, value).second &&
                (name == "content-length" || name == "transfer-encoding" ||
                 name == "content-encoding" || name == "location"))
                throw std::runtime_error("Duplicate HTTP framing or redirect header");
        }
    }

    template <typename Sink>
    void read_exact(std::size_t size, Sink& sink)
    {
        while (size != 0)
        {
            if (!fill()) throw std::runtime_error("Incomplete HTTP response body");
            const auto count = std::min(size, pending_.size());
            sink(pending_.substr(0, count));
            pending_.remove_prefix(count);
            size -= count;
        }
    }
};

class ResponseBody
{
   public:
    ResponseBody(const HttpRequest& request, HttpResponse& response)
        : request_(request), response_(response)
    {
        const auto it = response.headers.find("content-encoding");
        if (it == response.headers.end()) return;
        const auto encoding = lower(it->second);
        if (encoding == "identity") return;
#ifdef PI_HAVE_ZLIB
        if (request.accept_compression && (encoding == "gzip" || encoding == "deflate"))
        {
            if (inflateInit2(&stream_, encoding == "gzip" ? 16 + MAX_WBITS : MAX_WBITS) != Z_OK)
                throw std::runtime_error("Cannot initialize HTTP decompression");
            compressed_ = true;
            return;
        }
#endif
        throw std::runtime_error("Unsupported HTTP content encoding");
    }

    ~ResponseBody()
    {
#ifdef PI_HAVE_ZLIB
        if (compressed_) inflateEnd(&stream_);
#endif
    }
    ResponseBody(const ResponseBody&) = delete;
    ResponseBody& operator=(const ResponseBody&) = delete;

    void operator()(std::string_view bytes)
    {
#ifdef PI_HAVE_ZLIB
        if (compressed_)
        {
            if (finished_) throw std::runtime_error("Trailing compressed data");
            std::array<unsigned char, 16384> output;
            stream_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data()));
            stream_.avail_in = static_cast<uInt>(bytes.size());
            do
            {
                stream_.next_out = output.data();
                stream_.avail_out = static_cast<uInt>(output.size());
                const int result = inflate(&stream_, Z_NO_FLUSH);
                if (result == Z_BUF_ERROR && !stream_.avail_in) break;
                if (result != Z_OK && result != Z_STREAM_END)
                    throw std::runtime_error("Invalid compressed HTTP response");
                deliver({reinterpret_cast<const char*>(output.data()),
                         output.size() - stream_.avail_out});
                if (result == Z_STREAM_END)
                {
                    if (stream_.avail_in) throw std::runtime_error("Trailing compressed data");
                    finished_ = true;
                    break;
                }
            } while (stream_.avail_in || !stream_.avail_out);
            return;
        }
#endif
        deliver(bytes);
    }

    void finish() const
    {
#ifdef PI_HAVE_ZLIB
        if (compressed_ && !finished_)
            throw std::runtime_error("Incomplete compressed HTTP response");
#endif
    }

   private:
    const HttpRequest& request_;
    HttpResponse& response_;
#ifdef PI_HAVE_ZLIB
    z_stream stream_{};
    bool compressed_ = false;
    bool finished_ = false;
#endif

    void deliver(std::string_view bytes)
    {
        if (bytes.empty()) return;
        if (request_.collect_body || response_.status_code >= 400)
        {
            if (bytes.size() > request_.max_body_bytes - response_.body.size())
                throw std::runtime_error("response too large (max " +
                                         std::to_string(request_.max_body_bytes) + " bytes)");
            response_.body += bytes;
        }
        if (response_.status_code < 400 && request_.on_chunk)
            request_.on_chunk(bytes.data(), bytes.size());
    }
};

Clock::time_point deadline(std::chrono::milliseconds timeout)
{
    const auto now = Clock::now();
    if (timeout.count() < 0) throw std::runtime_error("Invalid HTTP timeout");
    if (timeout.count() == 0 || timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(
                                               Clock::time_point::max() - now))
        return Clock::time_point::max();
    return now + timeout;
}

void tunnel(Socket& socket, const Url& url)
{
    const auto target = url.authority(true);
    socket.write_all("CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n");
    const auto reply = Reader(socket).read_head();
    if (reply.status_code / 100 != 2)
        throw std::runtime_error("HTTP proxy CONNECT failed: " + std::to_string(reply.status_code));
}

class SocketHttpClient final : public HttpClient
{
   public:
    explicit SocketHttpClient(std::shared_ptr<std::atomic<bool>> abort) : abort_(std::move(abort))
    {
    }

    HttpResponse request(const HttpRequest& req) override
    {
        const auto end = deadline(req.timeout);
        auto url = parse_url(req.url);
        auto method = req.method;
        bool forward_headers = true;
        for (unsigned redirects = 0;; ++redirects)
        {
            const auto proxy = proxy_for(url);
            const auto head = request_head(req, url, proxy && !url.tls, method, forward_headers);
            const auto& peer = proxy ? *proxy : url;
            Socket socket(peer.host, peer.port, std::min(end, deadline(req.connect_timeout)),
                          abort_);
            if (proxy && url.tls) tunnel(socket, url);
            if (url.tls) socket.start_tls(url.host);
            socket.set_deadline(end);
            socket.write_all(head);
            if (method == "POST") socket.write_all(req.body);

            Reader reader(socket);
            auto response = reader.read_head();
            const auto status = response.status_code;
            const auto location = response.headers.find("location");
            if (req.max_redirects && location != response.headers.end() &&
                (status == 301 || status == 302 || status == 303 || status == 307 || status == 308))
            {
                if (redirects >= req.max_redirects)
                    throw std::runtime_error("Too many HTTP redirects");
                auto next = redirect_url(url, location->second);
                if (status <= 303 && method == "POST") method = "GET";
                if (!url.same_origin(next))
                {
                    if (url.tls && !next.tls) throw std::runtime_error("HTTPS downgrade blocked");
                    if (!req.allow_cross_origin_redirects || method == "POST")
                        throw std::runtime_error("Cross-origin HTTP redirect blocked");
                    forward_headers = false;
                }
                url = std::move(next);
                continue;
            }

            if (req.on_response) req.on_response(static_cast<int>(status), response.headers);
            socket.check_deadline();
            if (method != "HEAD" && status != 204 && status != 205 && status != 304)
            {
                ResponseBody sink(req, response);
                reader.read_body(response.headers, sink);
                sink.finish();
                socket.check_deadline();
            }
            return response;
        }
    }

   private:
    std::shared_ptr<std::atomic<bool>> abort_;
};
}  // namespace

bool same_http_origin(std::string_view lhs, std::string_view rhs)
{
    try
    {
        return parse_url(lhs).same_origin(parse_url(rhs));
    }
    catch (const std::runtime_error&)
    {
        return false;
    }
}

std::unique_ptr<HttpClient> make_http_client(std::shared_ptr<std::atomic<bool>> abort)
{
    return std::make_unique<SocketHttpClient>(std::move(abort));
}
}  // namespace pi::net
