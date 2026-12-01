// SPDX-License-Identifier: GPL-3.0-or-later
// TLS client over a TcpSocket (mbedTLS, statically linked).
//
// The server certificate is not validated against a CA: RDP servers use
// self-signed certificates. The SHA-256 fingerprint of the certificate is
// exposed so the caller can pin it (trust on first use).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "net/socket.h"

namespace urdpc {

class TlsClient
{
public:
    TlsClient();
    ~TlsClient();
    TlsClient(const TlsClient&) = delete;
    TlsClient& operator=(const TlsClient&) = delete;

    bool handshake(TcpSocket* sock, const std::string& server_name, std::string* err);
    bool write_all(const uint8_t* p, size_t n);
    // >0 bytes, 0 closed, <0 error.
    long read_some(uint8_t* p, size_t n);
    // Bytes buffered inside the TLS layer, decrypted or still raw (poll cannot see them).
    size_t pending() const;

    const std::vector<uint8_t>& cert_sha256() const { return cert_sha256_; }
    const std::vector<uint8_t>& public_key() const { return public_key_; }  // SubjectPublicKey, for CredSSP
    std::string version() const;
    std::string cipher() const;

private:
    struct Impl;
    static int bio_recv_buffered(void* ctx, unsigned char* buf, size_t len);
    static int bio_send_impl(void* ctx, const unsigned char* buf, size_t len);
    std::unique_ptr<Impl> d_;
    std::vector<uint8_t> cert_sha256_;
    std::vector<uint8_t> public_key_;
};

std::string hex(const std::vector<uint8_t>& b, char sep = ':');

}  // namespace urdpc
