// SPDX-License-Identifier: GPL-3.0-or-later
// Drives an RdpClient over TCP + TLS on one I/O thread.
//
// mbedTLS does not allow reads and writes on one context from two threads,
// so everything that touches the connection runs on the thread calling
// run(); other threads queue work with post(), which wakes that thread.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "client/rdp_client.h"
#include "net/socket.h"
#include "net/tls.h"

namespace urdpc {

class NativeConnection
{
public:
    NativeConnection(ClientConfig cfg, ClientEvents* events);

    // Connects and runs until the session ends or stop() is called.
    // Returns false with *err set on failure.
    bool run(const std::string& host, uint16_t port, std::string* err);
    // Called after the TLS handshake with the SHA-256 of the server's
    // certificate; false (with *err) ends the connection. Set before run().
    using CertVerifier = std::function<bool(const std::vector<uint8_t>& sha256, std::string* err)>;
    void set_cert_verifier(CertVerifier v) { verify_cert_ = std::move(v); }
    // Any thread.
    void stop();
    void post(std::function<void(RdpClient&)> fn);

    // Valid after the TLS handshake.
    const TlsClient& tls() const { return tls_; }
    RdpClient& client() { return client_; }

private:
    bool flush();

    RdpClient client_;
    CertVerifier verify_cert_;
    TcpSocket sock_;
    TlsClient tls_;
    bool tls_on_ = false;
    Wakeup wake_;
    std::atomic<bool> stop_{false};
    std::mutex mx_;
    std::vector<std::function<void(RdpClient&)>> tasks_;
};

}  // namespace urdpc
