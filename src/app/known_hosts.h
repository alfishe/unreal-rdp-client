// SPDX-License-Identifier: GPL-3.0-or-later
// Server certificates seen before (trust on first use).
//
// RDP servers mostly present self-signed certificates, so there is no CA to
// check them against. The first certificate of a host is remembered; a
// different one later means another server, or one that changed its
// certificate, and the connection is refused until the user decides. With
// "trust any certificate" (a global setting, for home networks) nothing is
// checked or remembered.
//
// File: one line per server, "HOST:PORT SHA256-HEX"; '#' starts a comment.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace urdpc {

enum class CertCheck { Known, New, Changed };
enum class CertDecision { Accept, AcceptAndRemember, Refuse };

CertDecision decide_cert(bool trust_any, CertCheck check);

class KnownHosts;
// The whole check for a connection: false with *err to refuse; *note gets a
// line for the log (certificate not checked, new server remembered, ...).
bool verify_server_cert(bool trust_any, const KnownHosts& known, const std::string& host, uint16_t port,
                        const std::string& fingerprint, std::string* err, std::string* note);

class KnownHosts
{
public:
    explicit KnownHosts(std::string path) : path_(std::move(path)) {}

    // *stored gets the remembered fingerprint for Changed.
    CertCheck check(const std::string& host, uint16_t port, const std::string& sha256_hex,
                    std::string* stored = nullptr) const;
    // Adds or replaces the entry; creates the directory. False on I/O errors.
    bool remember(const std::string& host, uint16_t port, const std::string& sha256_hex) const;
    const std::string& path() const { return path_; }

private:
    std::string path_;
};

}  // namespace urdpc
