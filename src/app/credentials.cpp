// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/credentials.h"

#include "app/private_file.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <vector>


namespace urdpc {

namespace {

std::string key_of(const std::string& host, uint16_t port)
{
    std::string h = host;
    std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return h + ":" + std::to_string(port);
}

std::string escape(const std::string& s)
{
    std::string out;
    for (const char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        default: out += c;
        }
    }
    return out;
}

std::string unescape(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '\\' || i + 1 == s.size()) {
            out += s[i];
            continue;
        }
        switch (s[++i]) {
        case 't': out += '\t'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        default: out += s[i];
        }
    }
    return out;
}

std::vector<std::string> split_tabs(const std::string& line)
{
    std::vector<std::string> f;
    size_t pos = 0;
    while (true) {
        const size_t t = line.find('\t', pos);
        f.push_back(line.substr(pos, t == std::string::npos ? std::string::npos : t - pos));
        if (t == std::string::npos)
            return f;
        pos = t + 1;
    }
}

std::vector<std::string> read_lines(const std::string& path)
{
    std::vector<std::string> lines;
    std::ifstream in(path);
    for (std::string l; std::getline(in, l);)
        lines.push_back(l);
    return lines;
}

bool write_private(const std::string& path, const std::vector<std::string>& lines)
{
    std::string data;
    for (const auto& l : lines)
        data += l + "\n";
    return write_private_file(path, data);
}

}  // namespace

std::optional<Login> CredentialStore::find(const std::string& host, uint16_t port) const
{
    const std::string key = key_of(host, port);
    for (const auto& l : read_lines(path_)) {
        const auto f = split_tabs(l);
        if (f.size() == 3 && f[0] == key)
            return Login{unescape(f[1]), unescape(f[2])};
    }
    return std::nullopt;
}

bool CredentialStore::save(const std::string& host, uint16_t port, const Login& login) const
{
    const std::string key = key_of(host, port);
    std::vector<std::string> lines;
    for (const auto& l : read_lines(path_))
        if (split_tabs(l)[0] != key)
            lines.push_back(l);
    lines.push_back(key + "\t" + escape(login.user) + "\t" + escape(login.password));
    return write_private(path_, lines);
}

bool CredentialStore::same_host(const std::string& a, const std::string& b)
{
    return key_of(a, 0) == key_of(b, 0);
}

bool CredentialStore::forget(const std::string& host, uint16_t port) const
{
    const std::string key = key_of(host, port);
    std::vector<std::string> lines;
    bool found = false;
    for (const auto& l : read_lines(path_)) {
        if (split_tabs(l)[0] == key)
            found = true;
        else
            lines.push_back(l);
    }
    return found ? write_private(path_, lines) : true;
}

}  // namespace urdpc
