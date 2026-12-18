// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal TCP socket and a wakeup handle for poll loops.
//
// Its calls block, but never for good: cancel() from another thread ends any
// of them within kCancelMs (a server that does not answer must not keep the
// window from closing), and a connection whose peer is gone fails after
// kDeadSeconds instead of the system's minutes.
#pragma once

#include <atomic>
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

    static constexpr int kCancelMs = 50;
    static constexpr int kDeadSeconds = 20;

    // timeout_ms: for each address of the host
    bool connect(const std::string& host, uint16_t port, std::string* err, int timeout_ms = 15000);
    void close();
    // Any thread: the call in progress fails soon, all later ones at once.
    void cancel() { cancelled_ = true; }
    bool cancelled() const { return cancelled_; }
    bool send_all(const uint8_t* p, size_t n);
    // >0 bytes read, 0 orderly close, <0 error.
    long recv_some(uint8_t* p, size_t n);
    socket_t fd() const { return fd_; }
    bool valid() const { return fd_ != kInvalidSocket; }
    // Why the last send_all() or recv_some() failed, the system's words and
    // number; empty without an error.
    const std::string& last_error() const { return error_; }
    // It failed by the network's doing (no answer, no route), not by the
    // peer's (reset, closed) or cancel().
    bool network_lost() const { return network_lost_; }

private:
    // until fd_ can be read or written; false: cancelled or poll failed
    bool wait_io(bool write);
    socket_t fd_ = kInvalidSocket;
    std::atomic<bool> cancelled_{false};
    std::string error_;
    bool network_lost_ = false;
    void failed(int e);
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
