// SPDX-License-Identifier: GPL-3.0-or-later
#include "net/socket.h"

#include <cerrno>
#include <cstring>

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

bool TcpSocket::connect(const std::string& host, uint16_t port, std::string* err)
{
    ensure_wsa();
    close();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string service = std::to_string(port);
    const int rc = getaddrinfo(host.c_str(), service.c_str(), &hints, &res);
    if (rc != 0) {
        if (err)
            *err = "cannot resolve " + host + ": " + gai_strerror(rc);
        return false;
    }
    std::string last = "no addresses";
    for (addrinfo* a = res; a; a = a->ai_next) {
        const socket_t s = static_cast<socket_t>(::socket(a->ai_family, a->ai_socktype, a->ai_protocol));
        if (s == kInvalidSocket)
            continue;
        if (::connect(s, a->ai_addr, static_cast<int>(a->ai_addrlen)) == 0) {
            fd_ = s;
            break;
        }
        const int e = errno;  // before anything that may change it
        last = std::strerror(e);
#ifdef __APPLE__
        // macOS refuses local addresses this way to an app without the user's
        // Local Network permission (a started app, not one run from a terminal)
        if (e == EHOSTUNREACH)
            last += " (or no Local Network permission: System Settings, Privacy & Security, Local Network)";
#endif
        close_socket(s);
    }
    freeaddrinfo(res);
    if (fd_ == kInvalidSocket) {
        if (err)
            *err = "cannot connect to " + host + ":" + service + ": " + last;
        return false;
    }
    int one = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return true;
}

bool TcpSocket::send_all(const uint8_t* p, size_t n)
{
    while (n > 0) {
#ifdef _WIN32
        const int k = ::send(static_cast<SOCKET>(fd_), reinterpret_cast<const char*>(p),
                             static_cast<int>(n > 0x7FFFFFFF ? 0x7FFFFFFF : n), 0);
#elif defined(MSG_NOSIGNAL)
        const ssize_t k = ::send(fd_, p, n, MSG_NOSIGNAL);
#else
        const ssize_t k = ::send(fd_, p, n, 0);
#endif
        if (k <= 0) {
#ifndef _WIN32
            if (k < 0 && errno == EINTR)
                continue;
#endif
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
#ifdef _WIN32
        const int k = ::recv(static_cast<SOCKET>(fd_), reinterpret_cast<char*>(p),
                             static_cast<int>(n > 0x7FFFFFFF ? 0x7FFFFFFF : n), 0);
        return k;
#else
        const ssize_t k = ::recv(fd_, p, n, 0);
        if (k < 0 && errno == EINTR)
            continue;
        return static_cast<long>(k);
#endif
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
