// SPDX-License-Identifier: GPL-3.0-or-later
// Server certificates seen before (trust on first use).
//
// RDP servers mostly present self-signed certificates, so there is no CA to
// check them against. The first certificate of a host is remembered; a
// different one later means another server, or one that changed its
// certificate: the connection is refused, the user is asked, and if the new
// one is trusted it replaces the old one and urdpc connects again. With
// "trust any certificate" (a global setting, for home networks) nothing is
// checked or remembered.
//
// File: one line per server, "HOST:PORT SHA256-HEX"; '#' starts a comment.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace urdpc {

enum class CertCheck { Known, New, Changed };
enum class CertDecision { Accept, AcceptAndRemember, Refuse };

CertDecision decide_cert(bool trust_any, CertCheck check);

// A certificate refused because the server's changed: the remembered one
// and the one it showed
struct CertChange
{
    std::string known;
    std::string now;
};

class KnownHosts;
// The whole check for a connection: false with *err to refuse; *note gets a
// line for the log (certificate not checked, new server remembered, ...);
// *change (if given) what changed when it was refused for that.
bool verify_server_cert(bool trust_any, const KnownHosts& known, const std::string& host, uint16_t port,
                        const std::string& fingerprint, std::string* err, std::string* note,
                        CertChange* change = nullptr);

// The question for the user after a refused CertChange
std::string changed_cert_question(const std::string& host, uint16_t port, const CertChange& change);
// After a refused CertChange: ask (the user, with changed_cert_question)
// whether the new certificate is trusted. Yes: it replaces the old one and
// true (connect again); no, or it cannot be written: false. *note gets a
// line for the log.
bool trust_changed_cert(const KnownHosts& known, const std::string& host, uint16_t port, const CertChange& change,
                        const std::function<bool(const std::string& question)>& ask, std::string* note);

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
