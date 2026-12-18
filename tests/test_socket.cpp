// SPDX-License-Identifier: GPL-3.0-or-later
// A connection that can always be ended, on loopback:
// - stopped while connecting, in the TLS handshake and the X.224 exchange of
//   a server that accepts and says nothing: run() returns soon, no failure
//   (the window used to hang at its close until the system gave up);
// - send_all() to a peer that does not read and recv_some() from one that
//   does not write end when cancelled;
// - big transfers through the non-blocking socket arrive whole;
// - a failure says why, in the system's words.
#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#define CLOSE_FD(s) closesocket(static_cast<SOCKET>(s))
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#define CLOSE_FD(s) ::close(s)
#endif

#include <algorithm>
#include <chrono>
#include <functional>
#include <thread>
#include <vector>

#include "check.h"
#include "client/native_connection.h"
#include "net/socket.h"

using namespace urdpc;
using Clock = std::chrono::steady_clock;

namespace {

long ms_since(Clock::time_point t)
{
    return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count());
}

struct Listener
{
    socket_t fd;
    uint16_t port = 0;
    explicit Listener(int backlog = 8)
    {
        fd = static_cast<socket_t>(::socket(AF_INET, SOCK_STREAM, 0));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        CHECK(::listen(fd, backlog) == 0);
        socklen_t len = sizeof a;
        getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
    }
    socket_t accept() { return static_cast<socket_t>(::accept(fd, nullptr, nullptr)); }
    ~Listener() { CLOSE_FD(fd); }
};

// what `call` does is ended by `cancel` after 200 ms: how long it took
long cancelled_after(const std::function<void()>& call, const std::function<void()>& cancel)
{
    const auto t = Clock::now();
    std::thread th([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        cancel();
    });
    call();
    const long ms = ms_since(t);
    th.join();
    return ms;
}

void test_stop_silent_server()
{
    Listener l;
    ClientEvents events;
    NativeConnection c(ClientConfig{}, &events);
    std::string err;
    bool ok = false;
    const long ms = cancelled_after([&] { ok = c.run("127.0.0.1", l.port, &err); }, [&] { c.stop(); });
    CHECK(ok);
    CHECK(ms >= 190 && ms < 2000);
}

void test_stop_in_handshake()
{
    Listener l;
    std::thread server([&] {
        // X.224: TLS chosen, then silence
        const socket_t s = l.accept();
        char buf[512];
        (void)::recv(s, buf, sizeof buf, 0);
        const unsigned char confirm[] = {3, 0, 0, 19, 14, 0xD0, 0, 0, 0x12, 0x34, 0, 2, 0, 8, 0, 1, 0, 0, 0};
        (void)::send(s, reinterpret_cast<const char*>(confirm), sizeof confirm, 0);
        while (::recv(s, buf, sizeof buf, 0) > 0) {
        }
        CLOSE_FD(s);
    });
    long ms = 0;
    bool ok = false;
    {
        ClientEvents events;
        NativeConnection c(ClientConfig{}, &events);
        std::string err;
        ms = cancelled_after([&] { ok = c.run("127.0.0.1", l.port, &err); }, [&] { c.stop(); });
        if (!ok)
            std::printf("  %s\n", err.c_str());
    }
    server.join();
    CHECK(ok);
    CHECK(ms >= 190 && ms < 2000);
}

// nobody answers the connect: given up in time, and at once when cancelled
void no_answer(const char* host, uint16_t port)
{
    std::string err;
    {
        TcpSocket s;
        const auto t = Clock::now();
        CHECK(!s.connect(host, port, &err, 300));
        CHECK(ms_since(t) < 2000);
        std::printf("no answer: %s\n", err.c_str());
    }
    TcpSocket s;
    bool ok = true;
    const long ms = cancelled_after([&] { ok = s.connect(host, port, &err, 30000); }, [&] { s.cancel(); });
    CHECK(!ok);
    CHECK(ms < 2000);
}

void test_cancel_connect()
{
#ifdef __linux__
    // a full backlog (the other systems refuse)
    Listener l(0);
    std::vector<int> fill;
    for (int i = 0; i < 8; i++) {
        const int s = ::socket(AF_INET, SOCK_STREAM, 0);
        fcntl(s, F_SETFL, O_NONBLOCK);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(l.port);
        (void)::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
        fill.push_back(s);
    }
    no_answer("127.0.0.1", l.port);
    for (const int f : fill)
        CLOSE_FD(f);
#else
    no_answer("192.0.2.1", 9);  // TEST-NET-1: nobody (a router may say so at once)
#endif
}

void test_cancel_io()
{
    Listener l;
    std::string err;
    {
        TcpSocket s;
        CHECK(s.connect("127.0.0.1", l.port, &err));
        const socket_t peer = l.accept();
        uint8_t b[16];
        long n = 0;
        const long ms = cancelled_after([&] { n = s.recv_some(b, sizeof b); }, [&] { s.cancel(); });
        CHECK(n < 0);
        CHECK(ms >= 190 && ms < 2000);
        CLOSE_FD(peer);
    }
    TcpSocket s;
    CHECK(s.connect("127.0.0.1", l.port, &err));
    const socket_t peer = l.accept();
    // again and again: Windows takes a whole send while there is any room
    const std::vector<uint8_t> big(1 << 20, 7);
    int sent = 0;
    const long ms = cancelled_after(
        [&] {
            while (sent < 4096 && s.send_all(big.data(), big.size()))
                sent++;
        },
        [&] { s.cancel(); });
    CHECK(sent < 4096);
    CHECK(ms >= 190 && ms < 3000);
    CLOSE_FD(peer);
}

void test_transfer()
{
    Listener l;
    TcpSocket s;
    std::string err;
    CHECK(s.connect("127.0.0.1", l.port, &err));
    const socket_t peer = l.accept();
    std::vector<uint8_t> out(16 << 20);
    for (size_t i = 0; i < out.size(); i++)
        out[i] = static_cast<uint8_t>(i * 31 >> 3);
    // the peer sends everything back once it has it
    std::thread echo([&] {
        std::vector<char> b(out.size());
        size_t at = 0;
        while (at < b.size()) {
            const auto k = ::recv(peer, b.data() + at, static_cast<int>(std::min<size_t>(b.size() - at, 1 << 16)), 0);
            if (k <= 0)
                break;
            at += static_cast<size_t>(k);
        }
        for (size_t i = 0; i < at;) {
            const auto k = ::send(peer, b.data() + i, static_cast<int>(std::min<size_t>(at - i, 1 << 16)), 0);
            if (k <= 0)
                break;
            i += static_cast<size_t>(k);
        }
        CLOSE_FD(peer);
    });
    CHECK(s.send_all(out.data(), out.size()));
    std::vector<uint8_t> in;
    std::vector<uint8_t> b(100000);
    long k;
    while ((k = s.recv_some(b.data(), b.size())) > 0)
        in.insert(in.end(), b.begin(), b.begin() + k);
    CHECK(k == 0);
    CHECK(in == out);
    echo.join();
}

void test_errors()
{
    std::string err;
    uint16_t port = 0;
    {
        Listener l;
        port = l.port;
        TcpSocket s;
        CHECK(s.connect("127.0.0.1", l.port, &err));
        const socket_t peer = l.accept();
        linger reset{1, 0};
        setsockopt(peer, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof reset);
        CLOSE_FD(peer);
        uint8_t b[4];
        CHECK(s.recv_some(b, sizeof b) < 0);
        CHECK(!s.last_error().empty());
        std::printf("reset: %s\n", s.last_error().c_str());
    }
    TcpSocket s;
    const auto t = Clock::now();
    CHECK(!s.connect("127.0.0.1", port, &err));  // nobody listens any more
    CHECK(ms_since(t) < 5000);
    std::printf("refused: %s\n", err.c_str());
    CHECK(err.find("no answer") == std::string::npos);
}

}  // namespace

int main()
{
    { Wakeup w; }  // starts Winsock
    test_stop_silent_server();
    test_stop_in_handshake();
    test_cancel_connect();
    test_cancel_io();
    test_transfer();
    test_errors();
    return test::result();
}
