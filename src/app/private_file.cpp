// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/private_file.h"

#include <filesystem>
#include <fstream>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace urdpc {

std::optional<std::string> read_file(const std::string& path, size_t max_bytes)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return std::nullopt;
    std::string data;
    char buf[16384];
    while (in.read(buf, sizeof buf) || in.gcount() > 0) {
        data.append(buf, static_cast<size_t>(in.gcount()));
        if (data.size() > max_bytes)
            return std::nullopt;
    }
    if (in.bad())
        return std::nullopt;
    return data;
}

bool write_private_file(const std::string& path, const std::string& data)
{
    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path())
        std::filesystem::create_directories(p.parent_path(), ec);
    const std::string tmp = path + ".tmp";
#if defined(_WIN32)
    {
        std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
        if (!out || !(out << data) || !out.flush())
            return false;
    }
#else
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return false;
    (void)::fchmod(fd, 0600);  // an old tmp file may have had other bits
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n <= 0) {
            ::close(fd);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    if (::close(fd) != 0)
        return false;
#endif
    std::filesystem::rename(tmp, p, ec);
    return !ec;
}

}  // namespace urdpc
