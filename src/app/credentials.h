// SPDX-License-Identifier: GPL-3.0-or-later
// Remembered logins: one user name and password per server (host:port).
//
// A plain file readable by the user only (0600) in the configuration
// directory; the protection is the operating system's (file permissions,
// disk encryption).
//
// File: one line per server, "HOST:PORT<TAB>USER<TAB>PASSWORD", with '\',
// tab and line breaks in the values written as \\, \t, \n, \r.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace urdpc {

struct Login
{
    std::string user;
    std::string password;
};

class CredentialStore
{
public:
    explicit CredentialStore(std::string path) : path_(std::move(path)) {}

    std::optional<Login> find(const std::string& host, uint16_t port) const;
    // Adds or replaces; the file is created with mode 0600. False on errors.
    bool save(const std::string& host, uint16_t port, const Login& login) const;
    bool forget(const std::string& host, uint16_t port) const;
    const std::string& path() const { return path_; }
    // host names as the store compares them (case does not matter)
    static bool same_host(const std::string& a, const std::string& b);

private:
    std::string path_;
};

}  // namespace urdpc
