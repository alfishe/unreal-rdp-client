// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/known_hosts.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace urdpc {

namespace {

std::string key_of(const std::string& host, uint16_t port)
{
    std::string h = host;
    std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return h + ":" + std::to_string(port);
}

std::string normalize(const std::string& hex)
{
    std::string out;
    for (const char c : hex)
        if (std::isxdigit(static_cast<unsigned char>(c)))
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// (key, fingerprint) of a line, empty key for comments and blank lines
std::pair<std::string, std::string> parse_line(const std::string& line)
{
    std::istringstream in(line.substr(0, line.find('#')));
    std::string key, fp;
    in >> key >> fp;
    return {key, normalize(fp)};
}

}  // namespace

CertDecision decide_cert(bool trust_any, CertCheck check)
{
    if (trust_any)
        return CertDecision::Accept;
    switch (check) {
    case CertCheck::Known: return CertDecision::Accept;
    case CertCheck::New: return CertDecision::AcceptAndRemember;
    case CertCheck::Changed: return CertDecision::Refuse;
    }
    return CertDecision::Refuse;
}

bool verify_server_cert(bool trust_any, const KnownHosts& known, const std::string& host, uint16_t port,
                        const std::string& fingerprint, std::string* err, std::string* note, CertChange* change)
{
    std::string stored;
    const CertCheck c = trust_any ? CertCheck::New : known.check(host, port, fingerprint, &stored);
    switch (decide_cert(trust_any, c)) {
    case CertDecision::Accept:
        if (trust_any)
            *note = "server certificate " + fingerprint + " (not checked)";
        return true;
    case CertDecision::AcceptAndRemember:
        *note = known.remember(host, port, fingerprint)
                    ? "new server, certificate " + fingerprint + " remembered in " + known.path()
                    : "new server, certificate " + fingerprint + "; cannot write " + known.path();
        return true;
    case CertDecision::Refuse:
        break;
    }
    if (change)
        *change = {stored, normalize(fingerprint)};
    *err = "the server's certificate changed (now " + fingerprint + ", known " + stored +
           "); if that is expected, trust the new one when asked, remove the line from " + known.path() +
           " or connect with --trust-any-cert";
    return false;
}

std::string changed_cert_question(const std::string& host, uint16_t port, const CertChange& change)
{
    return "The certificate of " + key_of(host, port) + " changed.\n\nKnown: " + change.known +
           "\nNow:   " + change.now +
           "\n\nTrust the new one if the server's certificate was renewed or the server set up again. "
           "Otherwise another computer may be answering in its name.";
}

bool trust_changed_cert(const KnownHosts& known, const std::string& host, uint16_t port, const CertChange& change,
                        const std::function<bool(const std::string& question)>& ask, std::string* note)
{
    if (change.now.empty() || !ask || !ask(changed_cert_question(host, port, change))) {
        *note = "the new certificate was not trusted";
        return false;
    }
    if (!known.remember(host, port, change.now)) {
        *note = "the new certificate " + change.now + " is trusted, but " + known.path() + " cannot be written";
        return false;
    }
    *note = "the new certificate " + change.now + " trusted, remembered in " + known.path();
    return true;
}

CertCheck KnownHosts::check(const std::string& host, uint16_t port, const std::string& sha256_hex,
                            std::string* stored) const
{
    std::ifstream in(path_);
    const std::string key = key_of(host, port);
    const std::string fp = normalize(sha256_hex);
    std::string line;
    while (std::getline(in, line)) {
        const auto [k, f] = parse_line(line);
        if (k != key)
            continue;
        if (f == fp)
            return CertCheck::Known;
        if (stored)
            *stored = f;
        return CertCheck::Changed;
    }
    return CertCheck::New;
}

bool KnownHosts::remember(const std::string& host, uint16_t port, const std::string& sha256_hex) const
{
    const std::string key = key_of(host, port);
    std::vector<std::string> lines;
    {
        std::ifstream in(path_);
        std::string line;
        while (std::getline(in, line))
            if (parse_line(line).first != key)
                lines.push_back(line);
    }
    lines.push_back(key + " " + normalize(sha256_hex));
    std::error_code ec;
    const std::filesystem::path p(path_);
    if (p.has_parent_path())
        std::filesystem::create_directories(p.parent_path(), ec);
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out)
            return false;
        for (const auto& l : lines)
            out << l << '\n';
        if (!out.flush())
            return false;
    }
    std::filesystem::rename(tmp, p, ec);
    return !ec;
}

}  // namespace urdpc
