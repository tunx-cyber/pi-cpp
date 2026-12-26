#include "pi/net/socket.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>

#include <cerrno>

#include <algorithm>
#include <future>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "pi/util/scope_exit.h"

namespace pi::net
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Addresses = std::unique_ptr<addrinfo, decltype(&freeaddrinfo)>;

bool is_ip(const std::string& host)
{
    in6_addr addr{};
    return inet_pton(AF_INET, host.c_str(), &addr) == 1 ||
           inet_pton(AF_INET6, host.c_str(), &addr) == 1;
}

Addresses resolve(const std::string& host, uint16_t port)
{
    // 取消后 getaddrinfo 可能仍在系统解析器里等待，限制此类工作的并发数。
    static std::atomic<int> pending{0};
    const int active = ++pending;
    ScopeExit done([]() noexcept { --pending; });
    if (active > 16) throw std::runtime_error("Too many pending DNS lookups");

    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* first = nullptr;
    const int error = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &first);
    if (error != 0)
        throw std::runtime_error(std::string("DNS lookup failed: ") + gai_strerror(error));
    return Addresses(first, freeaddrinfo);
}

[[noreturn]] void tls_error(const char* operation)
{
    char reason[256]{};
    ERR_error_string_n(ERR_get_error(), reason, sizeof(reason));
    throw std::runtime_error(std::string(operation) + ": " + reason);
}

// Linux 上 OpenSSL 内部用 write，无法逐次传入 MSG_NOSIGNAL。
// 只在当前线程的 TLS 操作期间屏蔽 SIGPIPE，保留调用方原有的信号状态。
#ifndef SO_NOSIGPIPE
class BlockSigpipe
{
   public:
    BlockSigpipe()
    {
        sigemptyset(&mask_);
        sigaddset(&mask_, SIGPIPE);
        const int error = pthread_sigmask(SIG_BLOCK, &mask_, &previous_);
        if (error != 0) throw std::system_error(error, std::generic_category(), "pthread_sigmask");
        sigset_t pending;
        drain_ = !sigismember(&previous_, SIGPIPE) && sigpending(&pending) == 0 &&
                 !sigismember(&pending, SIGPIPE);
    }

    ~BlockSigpipe()
    {
        if (drain_)
        {
            const timespec zero{};
            while (sigtimedwait(&mask_, nullptr, &zero) < 0 && errno == EINTR)
            {
            }
        }
        pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }

   private:
    sigset_t mask_{};
    sigset_t previous_{};
    bool drain_ = false;
};
#endif
}  // namespace

struct Socket::Tls
{
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};

    Tls(int fd, const std::string& host)
    {
        ERR_clear_error();
        std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx(SSL_CTX_new(TLS_client_method()),
                                                              SSL_CTX_free);
        if (!ctx || SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1 ||
            SSL_CTX_set_default_verify_paths(ctx.get()) != 1)
            tls_error("TLS trust store setup failed");
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
        ssl.reset(SSL_new(ctx.get()));
        if (!ssl || SSL_set_fd(ssl.get(), fd) != 1) tls_error("TLS setup failed");

        if (is_ip(host))
        {
            if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl.get()), host.c_str()) != 1)
                tls_error("TLS IP verification setup failed");
        }
        else if (SSL_set_tlsext_host_name(ssl.get(), host.c_str()) != 1 ||
                 SSL_set1_host(ssl.get(), host.c_str()) != 1)
        {
            tls_error("TLS hostname verification setup failed");
        }
    }
};

Socket::Socket(const std::string& host, uint16_t port, Deadline deadline,
               std::shared_ptr<std::atomic<bool>> abort)
    : deadline_(deadline), abort_(std::move(abort))
{
    check_deadline();
    Addresses addresses(nullptr, freeaddrinfo);
    if (is_ip(host))
    {
        addresses = resolve(host, port);
    }
    else
    {
        // getaddrinfo 没有可移植的超时参数。工作线程只拥有参数副本和 future 的共享状态。
        std::packaged_task<Addresses()> lookup([host, port] { return resolve(host, port); });
        auto ready = lookup.get_future();
        std::thread worker(std::move(lookup));
        try
        {
            while (ready.wait_until(std::min(deadline_, Clock::now() + 50ms)) !=
                   std::future_status::ready)
                check_deadline();
        }
        catch (...)
        {
            worker.detach();
            throw;
        }
        worker.join();
        addresses = ready.get();
    }

    int last_error = EHOSTUNREACH;
    for (auto* addr = addresses.get(); addr; addr = addr->ai_next)
    {
        check_deadline();
        int type = addr->ai_socktype;
#ifdef SOCK_CLOEXEC
        type |= SOCK_CLOEXEC;
#endif
        fd_.reset();
        const int fd = ::socket(addr->ai_family, type, addr->ai_protocol);
        if (fd < 0)
        {
            last_error = errno;
            continue;
        }
        fd_.reset(fd);
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
        {
            last_error = errno;
            continue;
        }
#ifdef SO_NOSIGPIPE
        const int one = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) < 0)
            throw std::system_error(errno, std::generic_category(), "SO_NOSIGPIPE");
#endif
        if (::connect(fd, addr->ai_addr, addr->ai_addrlen) == 0) return;
        last_error = errno;
        if (last_error != EINPROGRESS && last_error != EINTR) continue;

        wait_for(POLLOUT);
        socklen_t len = sizeof(last_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &last_error, &len) < 0) last_error = errno;
        if (last_error == 0) return;
    }
    throw std::system_error(last_error, std::generic_category(), "Connection failed");
}

Socket::~Socket() = default;

void Socket::check_deadline() const
{
    if (abort_ && abort_->load()) throw std::runtime_error("Request was aborted");
    if (Clock::now() >= deadline_) throw std::runtime_error("Timeout waiting for network");
}

void Socket::wait_for(short events) const
{
    pollfd fd{fd_.get(), events, 0};
    for (;;)
    {
        check_deadline();
        const auto remaining =
            std::chrono::ceil<std::chrono::milliseconds>(deadline_ - Clock::now());
        const int timeout = static_cast<int>(std::clamp(remaining, 0ms, 50ms).count());
        const int result = poll(&fd, 1, timeout);
        if (result > 0) return;  // 由 connect/read/write 报告具体错误或 EOF。
        if (result < 0 && errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "poll");
    }
}

bool Socket::retry_tls(int result) const
{
    const int error = SSL_get_error(tls_->ssl.get(), result);
    if (error == SSL_ERROR_ZERO_RETURN) return false;
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
    {
        wait_for(error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT);
        return true;
    }
    if (error == SSL_ERROR_SYSCALL && errno == EINTR) return true;
    const long verification = SSL_get_verify_result(tls_->ssl.get());
    if (verification != X509_V_OK)
        throw std::runtime_error(std::string("TLS certificate verification failed: ") +
                                 X509_verify_cert_error_string(verification));
    tls_error("TLS connection failed");
}

void Socket::start_tls(const std::string& host)
{
    tls_ = std::make_unique<Tls>(fd_.get(), host);
#ifndef SO_NOSIGPIPE
    BlockSigpipe guard;
#endif
    for (;;)
    {
        check_deadline();
        ERR_clear_error();
        errno = 0;
        const int result = SSL_connect(tls_->ssl.get());
        if (result == 1) return;
        if (!retry_tls(result)) throw std::runtime_error("Connection closed during TLS handshake");
    }
}

void Socket::write_all(std::string_view bytes)
{
    while (!bytes.empty())
    {
        check_deadline();
        if (tls_)
        {
#ifndef SO_NOSIGPIPE
            BlockSigpipe guard;
#endif
            std::size_t written = 0;
            ERR_clear_error();
            errno = 0;
            const int result = SSL_write_ex(tls_->ssl.get(), bytes.data(), bytes.size(), &written);
            if (result == 1)
                bytes.remove_prefix(written);
            else if (!retry_tls(result))
                throw std::runtime_error("TLS write failed");
            continue;
        }
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const ssize_t written = send(fd_.get(), bytes.data(), bytes.size(), flags);
        if (written > 0)
            bytes.remove_prefix(static_cast<std::size_t>(written));
        else if (written == 0)
            throw std::runtime_error("Connection closed during write");
        else if (errno == EAGAIN || errno == EWOULDBLOCK)
            wait_for(POLLOUT);
        else if (errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "send");
    }
}

std::size_t Socket::read(char* data, std::size_t size)
{
    for (;;)
    {
        check_deadline();
        if (tls_)
        {
#ifndef SO_NOSIGPIPE
            BlockSigpipe guard;
#endif
            std::size_t count = 0;
            ERR_clear_error();
            errno = 0;
            const int result = SSL_read_ex(tls_->ssl.get(), data, size, &count);
            if (result == 1) return count;
            if (!retry_tls(result)) return 0;
            continue;
        }
        const ssize_t count = recv(fd_.get(), data, size, 0);
        if (count >= 0) return static_cast<std::size_t>(count);
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            wait_for(POLLIN);
        else if (errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "recv");
    }
}
}  // namespace pi::net
