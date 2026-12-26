#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

#include <atomic>
#include <memory>
#include <string>
#include <string_view>

#include "pi/util/unique_fd.h"

namespace pi::net
{

/** 单连接，非阻塞 I/O。DNS、连接、TLS 握手和读写共用绝对截止时间。 */
class Socket
{
   public:
    using Deadline = std::chrono::steady_clock::time_point;
    Socket(const std::string& host, uint16_t port, Deadline deadline,
           std::shared_ptr<std::atomic<bool>> abort);
    ~Socket();

    void set_deadline(Deadline deadline) { deadline_ = deadline; }
    void start_tls(const std::string& host);
    void write_all(std::string_view bytes);
    std::size_t read(char* data, std::size_t size);
    void check_deadline() const;

   private:
    struct Tls;
    void wait_for(short events) const;
    bool retry_tls(int result) const;

    UniqueFd fd_;
    Deadline deadline_;
    std::shared_ptr<std::atomic<bool>> abort_;
    std::unique_ptr<Tls> tls_;
};

}  // namespace pi::net
