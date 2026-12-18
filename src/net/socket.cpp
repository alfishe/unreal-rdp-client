// SPDX-License-Identifier: GPL-3.0-or-later
#include "net/socket.h"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace urdpc {

#ifdef _WIN32
const socket_t kInvalidSocket = static_cast<socket_t>(INVALID_SOCKET);
namespace {
struct WsaInit
{
    WsaInit()
    {
        WSADATA d;
        WSAStartup(MAKEWORD(2, 2), &d);
    }
};
void ensure_wsa()
{
    static WsaInit init;
}
void close_socket(socket_t s) { closesocket(static_cast<SOCKET>(s)); }
}  // namespace
#else
const socket_t kInvalidSocket = -1;
namespace {
void ensure_wsa() {}
void close_socket(socket_t s) { ::close(s); }
}  // namespace
#endif

TcpSocket::~TcpSocket() { close(); }

void TcpSocket::close()
{
    if (fd_ != kInvalidSocket) {
        close_socket(fd_);
        fd_ = kInvalidSocket;
    }
}

namespace {

#ifdef _WIN32
int last_errno() { return WSAGetLastError(); }
bool would_block(int e) { return e == WSAEWOULDBLOCK; }
bool in_progress(int e) { return e == WSAEWOULDBLOCK; }
bool interrupted(int) { return false; }
bool peers_doing(int e) { return e == WSAECONNRESET || e == WSAESHUTDOWN; }
#else
int last_errno() { return errno; }
bool would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
bool in_progress(int e) { return e == EINPROGRESS || e == EINTR; }
bool interrupted(int e) { return e == EINTR; }
bool peers_doing(int e) { return e == ECONNRESET || e == EPIPE; }
#endif

std::string error_text(int e)
{
#ifdef __APPLE__
    // macOS refuses local addresses this way to an app without the user's
    // Local Network permission (a started app, not one run from a terminal),
    // at the start and in the middle of a connection
    if (e == EHOSTUNREACH)
        return std::system_category().message(e) +
               " (or no Local Network permission: System Settings, Privacy & Security, Local Network)";
#endif
    return std::system_category().message(e);
}

void set_option(socket_t s, int level, int name, int value)
{
    setsockopt(s, level, name, reinterpret_cast<const char*>(&value), sizeof(value));
}

void set_nonblocking(socket_t s)
{
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &on);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}

// A peer that is gone (its host down, the network cut) is noticed: while
// nothing is sent by probes, while something is by its missing acknowledgement.
void set_liveness(socket_t s)
{
    constexpr int kIdle = 10, kInterval = 2, kProbes = (TcpSocket::kDeadSeconds - kIdle) / kInterval;
    set_option(s, SOL_SOCKET, SO_KEEPALIVE, 1);
#if defined(__APPLE__)
    set_option(s, IPPROTO_TCP, TCP_KEEPALIVE, kIdle);
#elif defined(TCP_KEEPIDLE)
    set_option(s, IPPROTO_TCP, TCP_KEEPIDLE, kIdle);
#endif
#ifdef TCP_KEEPINTVL
    set_option(s, IPPROTO_TCP, TCP_KEEPINTVL, kInterval);
#endif
#ifdef TCP_KEEPCNT
    set_option(s, IPPROTO_TCP, TCP_KEEPCNT, kProbes);
#endif
#if defined(TCP_RXT_CONNDROPTIME)
    set_option(s, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, TcpSocket::kDeadSeconds);
#elif defined(TCP_USER_TIMEOUT)
    set_option(s, IPPROTO_TCP, TCP_USER_TIMEOUT, TcpSocket::kDeadSeconds * 1000);
#elif defined(TCP_MAXRT)
    set_option(s, IPPROTO_TCP, TCP_MAXRT, TcpSocket::kDeadSeconds);
#endif
    (void)kProbes;
}

// 1: ready (or an error to be read from the socket), 0: not yet, -1: failed
int poll_one(socket_t s, bool write, int timeout_ms)
{
#ifdef _WIN32
    // select(), not WSAPoll(): that one does not report a refused connection
    // before Windows 10 2004
    fd_set io, bad;
    FD_ZERO(&io);
    FD_ZERO(&bad);
    FD_SET(static_cast<SOCKET>(s), &io);
    FD_SET(static_cast<SOCKET>(s), &bad);
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    const int rc = select(0, write ? nullptr : &io, write ? &io : nullptr, &bad, &tv);
    return rc < 0 ? -1 : rc > 0 ? 1 : 0;
#else
    pollfd p{s, static_cast<short>(write ? POLLOUT : POLLIN), 0};
    const int rc = poll(&p, 1, timeout_ms);
    if (rc < 0)
        return errno == EINTR ? 0 : -1;
    return rc > 0 ? 1 : 0;
#endif
}

struct Lookup
{
    std::mutex mx;
    std::condition_variable cv;
    bool done = false;
    int rc = 0;
    addrinfo* res = nullptr;
    ~Lookup()
    {
        if (res)
            freeaddrinfo(res);
    }
};

}  // namespace

void TcpSocket::failed(int e)
{
    error_ = error_text(e);
    network_lost_ = !peers_doing(e);
}

bool TcpSocket::wait_io(bool write)
{
    while (!cancelled_) {
        const int r = poll_one(fd_, write, kCancelMs);
        if (r > 0)
            return true;
        if (r < 0) {
            failed(last_errno());
            return false;
        }
    }
    error_ = "cancelled";
    return false;
}

bool TcpSocket::connect(const std::string& host, uint16_t port, std::string* err, int timeout_ms)
{
    ensure_wsa();
    close();
    error_.clear();
    network_lost_ = false;
    const std::string service = std::to_string(port);
    // The lookup cannot be interrupted (a name server that does not answer:
    // half a minute): a thread of its own, left to itself when cancelled.
    auto look = std::make_shared<Lookup>();
    std::thread([look, host, service] {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        const int rc = getaddrinfo(host.c_str(), service.c_str(), &hints, &res);
        std::lock_guard lk(look->mx);
        look->rc = rc;
        look->res = rc == 0 ? res : nullptr;
        look->done = true;
        look->cv.notify_all();
    }).detach();
    {
        std::unique_lock lk(look->mx);
        while (!look->done && !cancelled_)
            look->cv.wait_for(lk, std::chrono::milliseconds(kCancelMs));
        if (cancelled_) {
            if (err)
                *err = "cancelled";
            return false;
        }
        if (look->rc != 0) {
            if (err)
                *err = "cannot resolve " + host + ": " + gai_strerror(look->rc);
            return false;
        }
    }
    std::string last = "no addresses";
    for (addrinfo* a = look->res; a && !cancelled_; a = a->ai_next) {
        const socket_t s = static_cast<socket_t>(::socket(a->ai_family, a->ai_socktype, a->ai_protocol));
        if (s == kInvalidSocket)
            continue;
        set_nonblocking(s);
        int e = 0;
        if (::connect(s, a->ai_addr, static_cast<int>(a->ai_addrlen)) != 0)
            e = last_errno();  // before anything that may change it
        if (e && in_progress(e)) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            int r = 0;
            while (r == 0 && !cancelled_ && std::chrono::steady_clock::now() < until)
                r = poll_one(s, true, kCancelMs);
            if (r > 0) {
                socklen_t len = sizeof(e);
                e = 0;
                getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&e), &len);
            } else {
                last = cancelled_ ? "cancelled" : "no answer";
                close_socket(s);
                continue;
            }
        }
        if (e == 0) {
            fd_ = s;
            break;
        }
        last = error_text(e);
        close_socket(s);
    }
    if (fd_ == kInvalidSocket) {
        if (err)
            *err = cancelled_ ? "cancelled" : "cannot connect to " + host + ":" + service + ": " + last;
        return false;
    }
    set_option(fd_, IPPROTO_TCP, TCP_NODELAY, 1);
    set_liveness(fd_);
#ifdef SO_NOSIGPIPE
    set_option(fd_, SOL_SOCKET, SO_NOSIGPIPE, 1);
#endif
    return true;
}

bool TcpSocket::send_all(const uint8_t* p, size_t n)
{
    while (n > 0) {
        if (cancelled_) {
            error_ = "cancelled";
            return false;
        }
#ifdef _WIN32
        const int k = ::send(static_cast<SOCKET>(fd_), reinterpret_cast<const char*>(p),
                             static_cast<int>(n > 0x7FFFFFFF ? 0x7FFFFFFF : n), 0);
#elif defined(MSG_NOSIGNAL)
        const ssize_t k = ::send(fd_, p, n, MSG_NOSIGNAL);
#else
        const ssize_t k = ::send(fd_, p, n, 0);
#endif
        if (k <= 0) {
            const int e = last_errno();
            if (interrupted(e))
                continue;
            if (would_block(e) && wait_io(true))
                continue;
            if (!would_block(e))
                failed(e);
            return false;
        }
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

long TcpSocket::recv_some(uint8_t* p, size_t n)
{
    for (;;) {
        if (cancelled_) {
            error_ = "cancelled";
            return -1;
        }
#ifdef _WIN32
        const int k = ::recv(static_cast<SOCKET>(fd_), reinterpret_cast<char*>(p),
                             static_cast<int>(n > 0x7FFFFFFF ? 0x7FFFFFFF : n), 0);
#else
        const ssize_t k = ::recv(fd_, p, n, 0);
#endif
        if (k >= 0)
            return static_cast<long>(k);
        const int e = last_errno();
        if (interrupted(e))
            continue;
        if (would_block(e) && wait_io(false))
            continue;
        if (!would_block(e))
            failed(e);
        return -1;
    }
}

Wakeup::Wakeup()
{
#ifdef _WIN32
    ensure_wsa();
    // loopback UDP pair: the write end sends a datagram to the read end
    SOCKET r = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCKET w = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(r, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    int len = sizeof(a);
    getsockname(r, reinterpret_cast<sockaddr*>(&a), &len);
    connect(w, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    u_long nb = 1;
    ioctlsocket(r, FIONBIO, &nb);
    rd_ = static_cast<socket_t>(r);
    wr_ = static_cast<socket_t>(w);
#else
    int p[2];
    if (pipe(p) == 0) {
        fcntl(p[0], F_SETFL, O_NONBLOCK);
        fcntl(p[1], F_SETFL, O_NONBLOCK);
        fcntl(p[0], F_SETFD, FD_CLOEXEC);
        fcntl(p[1], F_SETFD, FD_CLOEXEC);
        rd_ = p[0];
        wr_ = p[1];
    }
#endif
}

Wakeup::~Wakeup()
{
    if (rd_ != kInvalidSocket)
        close_socket(rd_);
    if (wr_ != kInvalidSocket)
        close_socket(wr_);
}

void Wakeup::signal()
{
    const char c = 1;
#ifdef _WIN32
    send(static_cast<SOCKET>(wr_), &c, 1, 0);
#else
    (void)!write(wr_, &c, 1);
#endif
}

void Wakeup::drain()
{
    char buf[64];
#ifdef _WIN32
    while (recv(static_cast<SOCKET>(rd_), buf, sizeof(buf), 0) > 0) {
    }
#else
    while (read(rd_, buf, sizeof(buf)) > 0) {
    }
#endif
}

int wait_readable(socket_t fd, socket_t wake, int timeout_ms)
{
#ifdef _WIN32
    WSAPOLLFD p[2] = {{static_cast<SOCKET>(fd), POLLRDNORM, 0}, {static_cast<SOCKET>(wake), POLLRDNORM, 0}};
    const int rc = WSAPoll(p, 2, timeout_ms);
#else
    pollfd p[2] = {{fd, POLLIN, 0}, {wake, POLLIN, 0}};
    int rc;
    do {
        rc = poll(p, 2, timeout_ms);
    } while (rc < 0 && errno == EINTR);
#endif
    if (rc < 0)
        return -1;
    int r = 0;
    if (p[0].revents)
        r |= 1;
    if (p[1].revents)
        r |= 2;
    return r;
}

}  // namespace urdpc
