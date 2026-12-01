// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal blocking TCP socket and a wakeup handle for poll loops.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace urdpc {

#ifdef _WIN32
using socket_t = uintptr_t;
#else
using socket_t = int;
#endif
extern const socket_t kInvalidSocket;

class TcpSocket
{
public:
    TcpSocket() = default;
    ~TcpSocket();
    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    bool connect(const std::string& host, uint16_t port, std::string* err);
    void close();
    bool send_all(const uint8_t* p, size_t n);
    // >0 bytes read, 0 orderly close, <0 error.
    long recv_some(uint8_t* p, size_t n);
    socket_t fd() const { return fd_; }
    bool valid() const { return fd_ != kInvalidSocket; }

private:
    socket_t fd_ = kInvalidSocket;
};

// Lets another thread interrupt poll(): a pipe on POSIX, a loopback socket
// pair on Windows.
class Wakeup
{
public:
    Wakeup();
    ~Wakeup();
    Wakeup(const Wakeup&) = delete;
    Wakeup& operator=(const Wakeup&) = delete;
    void signal();
    void drain();
    socket_t fd() const { return rd_; }

private:
    socket_t rd_ = kInvalidSocket;
    socket_t wr_ = kInvalidSocket;
};

// Waits until `fd` is readable or `wake` is signalled, up to timeout_ms.
// Returns bit 1 for fd, bit 2 for wake, 0 on timeout, -1 on error.
int wait_readable(socket_t fd, socket_t wake, int timeout_ms);

}  // namespace urdpc
