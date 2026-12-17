// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/session_registry.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>

#include "app/json.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace urdpc {

namespace fs = std::filesystem;

namespace {

std::string to_text(const SessionInfo& s)
{
    Json j = Json::object();
    j.set("pid", Json::integer(s.pid));
    j.set("host", Json::string(s.host));
    j.set("port", Json::integer(s.port));
    j.set("user", Json::string(s.user));
    j.set("phase_file", Json::string(s.phase_file));
    return to_json(j) + "\n";
}

std::optional<SessionInfo> from_text(const std::string& text)
{
    const auto j = parse_json(text);
    if (!j || j->type != Json::Type::Object)
        return std::nullopt;
    SessionInfo s;
    const auto pid = j->num("pid");
    const auto port = j->num("port");
    if (!pid || *pid <= 0 || !port || *port <= 0 || *port > 65535)
        return std::nullopt;
    s.pid = *pid;
    s.port = static_cast<uint16_t>(*port);
    s.host = j->str("host");
    s.user = j->str("user");
    s.phase_file = j->str("phase_file");
    if (s.host.empty())
        return std::nullopt;
    return s;
}

bool old_enough(const fs::path& p, int64_t stale_ms)
{
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec)
        return false;
    return fs::file_time_type::clock::now() - t > std::chrono::milliseconds(stale_ms);
}

#if defined(_WIN32)
fs::path native(const std::string& utf8)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
    return fs::path(w);
}

// the lock: a byte far past the text (Windows' locks are mandatory: the text
// stays readable)
OVERLAPPED lock_at()
{
    OVERLAPPED at{};
    at.OffsetHigh = 1;
    return at;
}
#endif

}  // namespace

#if defined(_WIN32)

SessionRecord::~SessionRecord()
{
    if (file_)
        CloseHandle(static_cast<HANDLE>(file_));  // deleted on close
}

bool SessionRecord::open(const std::string& dir, const SessionInfo& info)
{
    std::error_code ec;
    const fs::path d = native(dir);
    fs::create_directories(d, ec);
    const fs::path p = d / (std::to_string(info.pid) + ".json");
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    OVERLAPPED at = lock_at();
    const std::string text = to_text(info);
    DWORD n = 0;
    if (!LockFileEx(f, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at) ||
        !WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &n, nullptr) || n != text.size()) {
        CloseHandle(f);
        return false;
    }
    FlushFileBuffers(f);
    if (file_)
        CloseHandle(static_cast<HANDLE>(file_));
    file_ = f;
    return true;
}

std::vector<SessionInfo> live_sessions(const std::string& dir, int64_t stale_ms)
{
    std::vector<SessionInfo> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(native(dir), ec)) {
        if (e.path().extension() != ".json")
            continue;
        HANDLE f = CreateFileW(e.path().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE)
            continue;
        OVERLAPPED at = lock_at();
        if (LockFileEx(f, LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at)) {
            // nobody holds it: gone (a record being made is younger)
            OVERLAPPED un = lock_at();
            UnlockFileEx(f, 0, 1, 0, &un);
            CloseHandle(f);
            if (old_enough(e.path(), stale_ms)) {
                fs::remove(e.path(), ec);
                fs::remove(fs::path(e.path()).replace_extension(".phase"), ec);  // its own phase file
            }
            continue;
        }
        std::string text(4096, '\0');
        DWORD n = 0;
        const bool read = ReadFile(f, text.data(), static_cast<DWORD>(text.size()), &n, nullptr);
        CloseHandle(f);
        if (!read)
            continue;
        text.resize(n);
        if (auto s = from_text(text))
            out.push_back(*s);
    }
    std::sort(out.begin(), out.end(), [](const SessionInfo& a, const SessionInfo& b) { return a.pid < b.pid; });
    return out;
}

#else

SessionRecord::~SessionRecord()
{
    if (fd_ >= 0) {
        ::unlink(path_.c_str());
        ::close(fd_);
    }
}

bool SessionRecord::open(const std::string& dir, const SessionInfo& info)
{
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string path = dir + "/" + std::to_string(info.pid) + ".json";
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const std::string text = to_text(info);
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0 ||
        ::write(fd, text.data(), text.size()) != static_cast<ssize_t>(text.size())) {
        ::close(fd);
        ::unlink(path.c_str());
        return false;
    }
    if (fd_ >= 0) {
        ::unlink(path_.c_str());
        ::close(fd_);
    }
    fd_ = fd;
    path_ = path;
    return true;
}

std::vector<SessionInfo> live_sessions(const std::string& dir, int64_t stale_ms)
{
    std::vector<SessionInfo> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().extension() != ".json")
            continue;
        const int fd = ::open(e.path().c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (::flock(fd, LOCK_SH | LOCK_NB) == 0) {
            // nobody holds it: gone (a record being made is younger)
            ::close(fd);
            if (old_enough(e.path(), stale_ms)) {
                fs::remove(e.path(), ec);
                fs::remove(fs::path(e.path()).replace_extension(".phase"), ec);  // its own phase file
            }
            continue;
        }
        std::string text;
        char buf[1024];
        ssize_t n = 0;
        while (text.size() < 16384 && (n = ::read(fd, buf, sizeof buf)) > 0)
            text.append(buf, static_cast<size_t>(n));
        ::close(fd);
        if (auto s = from_text(text))
            out.push_back(*s);
    }
    std::sort(out.begin(), out.end(), [](const SessionInfo& a, const SessionInfo& b) { return a.pid < b.pid; });
    return out;
}

#endif

}  // namespace urdpc
