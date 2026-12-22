// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/clip_sync.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <functional>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace urdpc {

namespace {

constexpr size_t kKeepDone = 2;  // finished downloads a process keeps
std::atomic<uint32_t> g_dir_counter{0};

bool has_kind(const std::vector<ClipKind>& v, ClipKind k) { return std::find(v.begin(), v.end(), k) != v.end(); }

// --- the file system: paths are UTF-8 with '/' (also on Windows) ---

struct Info
{
    bool dir = false;
    bool reg = false;  // links and other things: neither
    uint64_t size = 0;
    uint64_t write_time = 0;  // FILETIME
};

#if defined(_WIN32)

std::wstring widen(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w, size_t len)
{
    if (len == 0)
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), s.data(), n, nullptr, nullptr);
    return s;
}

// an absolute path as the system takes it without its length limit and
// without names taken for devices ("\\?\C:\...", "\\?\UNC\server\...");
// empty if it is not absolute
std::wstring sys_path(const std::string& path)
{
    std::wstring w = widen(path);
    for (auto& c : w)
        if (c == L'/')
            c = L'\\';
    if (w.size() >= 3 && w[1] == L':' && w[2] == L'\\')
        return L"\\\\?\\" + w;
    if (w.size() >= 3 && w[0] == L'\\' && w[1] == L'\\' && w[2] != L'?')
        return L"\\\\?\\UNC\\" + w.substr(2);
    if (w.rfind(L"\\\\?\\", 0) == 0)
        return w;
    return {};
}

// the system's form back to ours: "C:/...", "//server/share/..."
std::string our_path(std::wstring w)
{
    if (w.rfind(L"\\\\?\\UNC\\", 0) == 0)
        w = L"\\\\" + w.substr(8);
    else if (w.rfind(L"\\\\?\\", 0) == 0)
        w = w.substr(4);
    std::string s = narrow(w.data(), w.size());
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

// a name Windows cannot keep as given: devices (CON, NUL, COM1.txt...),
// trailing dots or spaces, characters it refuses
bool windows_name_ok(const std::string& n)
{
    if (n.empty() || n.back() == '.' || n.back() == ' ')
        return false;
    if (n.find_first_of("<>\"|?*") != std::string::npos)
        return false;
    std::string base = n.substr(0, n.find('.'));
    while (!base.empty() && base.back() == ' ')
        base.pop_back();
    for (auto& c : base)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    static const char* const kDevices[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    for (const char* d : kDevices)
        if (base == d)
            return false;
    if (base.size() == 4 && (base.rfind("COM", 0) == 0 || base.rfind("LPT", 0) == 0) &&
        ((base[3] >= '0' && base[3] <= '9') || static_cast<unsigned char>(base[3]) >= 0x80))
        return false;
    // COM¹ ² ³ (UTF-8 C2 B9 / C2 B2 / C2 B3)
    if (base.size() == 5 && (base.rfind("COM", 0) == 0 || base.rfind("LPT", 0) == 0) &&
        static_cast<unsigned char>(base[3]) == 0xC2)
        return false;
    return true;
}

Info info_of(DWORD attrs, uint64_t size, FILETIME t)
{
    Info i;
    const bool link = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    i.dir = !link && (attrs & FILE_ATTRIBUTE_DIRECTORY);
    i.reg = !link && !(attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE));
    i.size = i.reg ? size : 0;
    i.write_time = (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    return i;
}

// the entry itself, links not followed
bool lstat_info(const std::string& path, Info* out)
{
    WIN32_FILE_ATTRIBUTE_DATA d{};
    const std::wstring w = sys_path(path);
    if (w.empty() || !GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &d))
        return false;
    *out = info_of(d.dwFileAttributes, (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow,
                   d.ftLastWriteTime);
    return true;
}

bool list_names(const std::string& dir, std::vector<std::string>* names)
{
    const std::wstring w = sys_path(dir);
    if (w.empty())
        return false;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW((w + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    do {
        const std::string n = narrow(fd.cFileName, wcslen(fd.cFileName));
        if (!n.empty() && n != "." && n != "..")
            names->push_back(n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}

void remove_tree(const std::string& dir)
{
    if (dir.empty())
        return;
    Info i;
    const std::wstring w = sys_path(dir);
    const DWORD attrs = w.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(w.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return;
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        std::vector<std::string> names;
        list_names(dir, &names);
        for (const auto& n : names)
            remove_tree(dir + "/" + n);
        RemoveDirectoryW(w.c_str());
    } else if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        RemoveDirectoryW(w.c_str());  // a link to a directory: the link only
    } else {
        if (attrs & FILE_ATTRIBUTE_READONLY)
            SetFileAttributesW(w.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
        DeleteFileW(w.c_str());
    }
}

bool make_dir(const std::string& path)  // false if anything is there
{
    const std::wstring w = sys_path(path);
    return !w.empty() && CreateDirectoryW(w.c_str(), nullptr);
}

bool is_real_dir(const std::wstring& w)
{
    const DWORD a = GetFileAttributesW(w.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
}

bool mkdirs(const std::string& path)
{
    const std::wstring w = sys_path(path);
    if (w.empty())
        return false;
    // the root ("\\?\C:\" or "\\?\UNC\server\share\") is there
    size_t i = w.rfind(L"\\\\?\\UNC\\", 0) == 0 ? w.find(L'\\', w.find(L'\\', 8) + 1) : 7;
    while (i != std::wstring::npos && i < w.size()) {
        const size_t j = w.find(L'\\', i + 1);
        const std::wstring cur = w.substr(0, j);
        if (!CreateDirectoryW(cur.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            return false;
        i = j;
    }
    return is_real_dir(w);
}

std::optional<std::string> real_path(const std::string& path, Info* info)
{
    // ours or the system's form; relative paths go by the current directory
    std::wstring w = sys_path(path);
    if (w.empty()) {
        std::wstring rel = widen(path);
        if (rel.empty())
            return std::nullopt;
        const DWORD n = GetFullPathNameW(rel.c_str(), 0, nullptr, nullptr);
        if (n == 0)
            return std::nullopt;
        std::wstring full(n, L'\0');
        const DWORD m = GetFullPathNameW(rel.c_str(), n, full.data(), nullptr);
        full.resize(m);
        w = sys_path(narrow(full.data(), full.size()));
        if (w.empty())
            return std::nullopt;
    }
    HANDLE h = CreateFileW(w.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::nullopt;
    BY_HANDLE_FILE_INFORMATION bi{};
    std::wstring final_path(32768, L'\0');
    const DWORD n = GetFinalPathNameByHandleW(h, final_path.data(), static_cast<DWORD>(final_path.size()), 0);
    const bool ok = GetFileInformationByHandle(h, &bi) && n > 0 && n < final_path.size();
    CloseHandle(h);
    if (!ok)
        return std::nullopt;
    final_path.resize(n);
    *info = info_of(bi.dwFileAttributes & ~FILE_ATTRIBUTE_REPARSE_POINT,
                    (static_cast<uint64_t>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow, bi.ftLastWriteTime);
    return our_path(final_path);
}

using FileH = intptr_t;  // HANDLE
constexpr FileH kNoFile = -1;

HANDLE handle(FileH f) { return reinterpret_cast<HANDLE>(f); }

void close_file(FileH f)
{
    if (f != kNoFile)
        CloseHandle(handle(f));
}

bool write_all(FileH f, const uint8_t* p, size_t n)
{
    while (n > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(n, 1u << 30));
        DWORD w = 0;
        if (!WriteFile(handle(f), p, chunk, &w, nullptr) || w == 0)
            return false;
        p += w;
        n -= w;
    }
    return true;
}

// a regular file to serve (a link at the end not followed); *size its size
FileH open_read(const std::string& path, uint64_t* size)
{
    const std::wstring w = sys_path(path);
    if (w.empty())
        return kNoFile;
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return kNoFile;
    BY_HANDLE_FILE_INFORMATION bi{};
    if (!GetFileInformationByHandle(h, &bi) || GetFileType(h) != FILE_TYPE_DISK ||
        (bi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        CloseHandle(h);
        return kNoFile;
    }
    *size = (static_cast<uint64_t>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
    return reinterpret_cast<FileH>(h);
}

size_t read_at(FileH f, uint64_t pos, uint8_t* p, size_t n)
{
    size_t got = 0;
    while (got < n) {
        OVERLAPPED o{};
        const uint64_t at = pos + got;
        o.Offset = static_cast<DWORD>(at);
        o.OffsetHigh = static_cast<DWORD>(at >> 32);
        DWORD r = 0;
        if (!ReadFile(handle(f), p + got, static_cast<DWORD>(std::min<size_t>(n - got, 1u << 30)), &r, &o) || r == 0)
            break;
        got += r;
    }
    return got;
}

// a download's directory (nothing kept open here: what is below it is
// checked as it is made)
bool open_root(const std::string& p, intptr_t* root)
{
    *root = 0;
    return is_real_dir(sys_path(p));
}

void close_root(intptr_t* root) { *root = -1; }

// creates f below the root (its parents as needed, nothing followed or
// overwritten); a file is opened for writing into *out. False on failure.
bool create_below(intptr_t, const std::string& root_path, const ClipFile& f, FileH* out)
{
    std::wstring cur = sys_path(root_path);
    if (cur.empty())
        return false;
    size_t i = 0;
    for (;;) {
        const size_t j = f.path.find('/', i);
        const std::string c = f.path.substr(i, j == std::string::npos ? std::string::npos : j - i);
        if (!windows_name_ok(c))
            return false;
        cur += L"\\" + widen(c);
        const bool leaf = j == std::string::npos;
        if (leaf && !f.directory) {
            HANDLE h = CreateFileW(cur.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return false;  // twice the same name, or something in the way
            *out = reinterpret_cast<FileH>(h);
            return true;
        }
        if (!CreateDirectoryW(cur.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            return false;
        if (!is_real_dir(cur))
            return false;
        if (leaf)
            return true;
        i = j + 1;
    }
}

bool process_gone(long pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h)
        return GetLastError() == ERROR_INVALID_PARAMETER;
    DWORD code = 0;
    const bool gone = GetExitCodeProcess(h, &code) && code != STILL_ACTIVE;
    CloseHandle(h);
    return gone;
}

long self_pid() { return static_cast<long>(GetCurrentProcessId()); }

#else

bool lstat_info(const std::string& path, Info* out)
{
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0)
        return false;
    out->dir = S_ISDIR(st.st_mode);
    out->reg = S_ISREG(st.st_mode);
    out->size = out->reg ? static_cast<uint64_t>(st.st_size) : 0;
    out->write_time = clip_unix_to_filetime(st.st_mtime);
    return true;
}

bool list_names(const std::string& dir, std::vector<std::string>* names)
{
    DIR* d = opendir(dir.c_str());
    if (!d)
        return false;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (n != "." && n != "..")
            names->push_back(n);
    }
    closedir(d);
    return true;
}

int remove_entry(const char* path, const struct stat*, int, struct FTW*) { return ::remove(path); }

void remove_tree(const std::string& dir)
{
    if (!dir.empty())
        nftw(dir.c_str(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

bool make_dir(const std::string& path) { return mkdir(path.c_str(), 0700) == 0; }

bool mkdirs(const std::string& path)
{
    size_t i = 0;
    while (i <= path.size()) {
        const size_t j = path.find('/', i);
        const size_t end = j == std::string::npos ? path.size() : j;
        const std::string cur = path.substr(0, end);
        if (!cur.empty() && mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST)
            return false;
        if (j == std::string::npos)
            break;
        i = j + 1;
    }
    struct stat st{};
    return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// links followed; *info of what the path ends at
std::optional<std::string> real_path(const std::string& path, Info* info)
{
    char* real = realpath(path.c_str(), nullptr);
    if (!real)
        return std::nullopt;
    std::string abs = real;
    free(real);
    struct stat st{};
    if (stat(abs.c_str(), &st) != 0)
        return std::nullopt;
    info->dir = S_ISDIR(st.st_mode);
    info->reg = S_ISREG(st.st_mode);
    info->size = info->reg ? static_cast<uint64_t>(st.st_size) : 0;
    info->write_time = clip_unix_to_filetime(st.st_mtime);
    return abs;
}

using FileH = intptr_t;  // a file descriptor
constexpr FileH kNoFile = -1;

void close_file(FileH f)
{
    if (f >= 0)
        ::close(static_cast<int>(f));
}

bool write_all(FileH f, const uint8_t* p, size_t n)
{
    while (n > 0) {
        const ssize_t w = write(static_cast<int>(f), p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return false;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

FileH open_read(const std::string& path, uint64_t* size)
{
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return kNoFile;
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return kNoFile;
    }
    *size = static_cast<uint64_t>(st.st_size);
    return fd;
}

size_t read_at(FileH f, uint64_t pos, uint8_t* p, size_t n)
{
    size_t got = 0;
    while (got < n) {
        const ssize_t r = pread(static_cast<int>(f), p + got, n - got, static_cast<off_t>(pos + got));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += static_cast<size_t>(r);
    }
    return got;
}

// a download's directory, kept open: nothing below it is followed
bool open_root(const std::string& p, intptr_t* root)
{
    *root = ::open(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    return *root >= 0;
}

void close_root(intptr_t* root)
{
    if (*root >= 0)
        ::close(static_cast<int>(*root));
    *root = -1;
}

// Opens (creating as needed) the directory of rel's parent below root_fd,
// never following links; *leaf gets the last component. -1 on failure.
int open_parent(int root_fd, const std::string& rel, std::string* leaf)
{
    int fd = dup(root_fd);
    if (fd < 0)
        return -1;
    size_t i = 0;
    for (;;) {
        const size_t j = rel.find('/', i);
        if (j == std::string::npos) {
            *leaf = rel.substr(i);
            return fd;
        }
        const std::string c = rel.substr(i, j - i);
        if (mkdirat(fd, c.c_str(), 0700) != 0 && errno != EEXIST) {
            ::close(fd);
            return -1;
        }
        const int next = openat(fd, c.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(fd);
        if (next < 0)
            return -1;
        fd = next;
        i = j + 1;
    }
}

bool create_below(intptr_t root, const std::string&, const ClipFile& f, FileH* out)
{
    std::string leaf;
    const int dir = open_parent(static_cast<int>(root), f.path, &leaf);
    if (dir < 0)
        return false;
    if (f.directory) {
        const bool ok = mkdirat(dir, leaf.c_str(), 0700) == 0 || errno == EEXIST;
        struct stat st{};
        const bool is_dir = ok && fstatat(dir, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
        ::close(dir);
        return is_dir;
    }
    const int fd = openat(dir, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    ::close(dir);
    if (fd < 0)
        return false;  // twice the same name, or something in the way
    *out = fd;
    return true;
}

bool process_gone(long pid) { return !(kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM); }

long self_pid() { return static_cast<long>(getpid()); }

#endif

// the last component of an absolute path
std::string base_name(const std::string& abs) { return abs.substr(abs.rfind('/') + 1); }

// a local entry and what is below it, depth first; false: too many
bool walk(const std::string& abs, const std::string& rel, std::vector<ClipFile>* files,
          std::vector<std::string>* where)
{
    std::vector<std::string> names;
    if (!list_names(abs, &names))
        return true;
    std::sort(names.begin(), names.end());
    for (const auto& n : names) {
        if (files->size() >= kMaxClipFiles)
            return false;
        const std::string a = abs + "/" + n;
        Info st;
        if (!lstat_info(a, &st))
            continue;
        const auto r = clip_safe_relative_path(rel + "/" + n);
        if (!r)
            continue;  // a name the other side cannot take
        ClipFile f;
        f.path = *r;
        f.write_time = st.write_time;
        if (st.dir) {
            f.directory = true;
            files->push_back(f);
            where->push_back(a);
            if (!walk(a, *r, files, where))
                return false;
        } else if (st.reg) {
            f.size = st.size;
            f.has_size = true;
            files->push_back(f);
            where->push_back(a);
        }
    }
    return true;
}

}  // namespace

int clip_cache_cleanup(const std::string& cache_dir)
{
    std::vector<std::string> names, gone;
    if (!list_names(cache_dir, &names))
        return 0;
    for (const auto& n : names) {
        const size_t dash = n.find('-');
        if (dash == std::string::npos || dash == 0 || dash > 10 || n.find_first_not_of("0123456789") != dash ||
            n.size() == dash + 1 || n.find_first_not_of("0123456789", dash + 1) != std::string::npos)
            continue;  // not ours
        const long pid = std::strtol(n.substr(0, dash).c_str(), nullptr, 10);
        if (pid <= 0 || pid > INT_MAX)
            continue;
        if (!process_gone(pid))
            continue;  // still there
        gone.push_back(cache_dir + "/" + n);
    }
    for (const auto& g : gone)
        remove_tree(g);
    return static_cast<int>(gone.size());
}

std::string clip_default_cache_dir()
{
#if defined(_WIN32)
    wchar_t buf[32768];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
    if (n == 0 || n >= 32768)
        return {};
    std::string base = our_path(std::wstring(buf, n));
    if (sys_path(base).empty())
        return {};
    return base + "/urdpc/clipboard";
#else
    const char* home = std::getenv("HOME");
#ifdef __APPLE__
    if (!home || !*home)
        return {};
    return std::string(home) + "/Library/Caches/urdpc/clipboard";
#else
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && *xdg == '/')
        return std::string(xdg) + "/urdpc/clipboard";
    if (!home || !*home)
        return {};
    return std::string(home) + "/.cache/urdpc/clipboard";
#endif
#endif
}

bool clip_list_local_files(const std::vector<std::string>& paths, std::vector<ClipFile>* files,
                           std::vector<std::string>* where)
{
    files->clear();
    where->clear();
    for (const auto& p : paths) {
        Info st;
        const auto real = real_path(p, &st);
        if (!real)
            continue;
        const std::string& abs = *real;
        const auto r = clip_safe_relative_path(base_name(abs));
        if (!r)
            continue;
        ClipFile f;
        f.path = *r;
        f.write_time = st.write_time;
        if (st.dir) {
            f.directory = true;
            files->push_back(f);
            where->push_back(abs);
            if (!walk(abs, *r, files, where))
                return false;
        } else if (st.reg) {
            f.size = st.size;
            f.has_size = true;
            files->push_back(f);
            where->push_back(abs);
        }
        if (files->size() > kMaxClipFiles)
            return false;
    }
    return !files->empty();
}

ClipSync::ClipSync(Config cfg, Post post, std::function<void()> wake_ui)
    : cfg_(std::move(cfg)), post_(std::move(post)), wake_ui_(std::move(wake_ui))
{
}

ClipSync::~ClipSync()
{
    {
        // the reader thread touches this only with reader_->mx held and
        // alive set; it is detached, a read may never return
        std::lock_guard lk(reader_->mx);
        reader_->alive = false;
    }
    reader_->cv.notify_all();
    std::lock_guard lk(mx_);
    closed_ = true;
    if (dl_.running)
        end_download_locked(false);
}

bool ClipSync::wait_reads(int ms)
{
    std::unique_lock lk(reader_->mx);
    return reader_->cv.wait_for(lk, std::chrono::milliseconds(ms),
                                [&] { return reader_->jobs.empty() && !reader_->busy; });
}

void ClipSync::log(const std::string& m) const
{
    if (cfg_.log)
        cfg_.log("clipboard: " + m);
}

uint64_t ClipSync::now_ms()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

std::string ClipSync::last_download_dir() const
{
    std::lock_guard lk(mx_);
    return last_dir_;
}

void ClipSync::close()
{
    {
        std::lock_guard lk(mx_);
        closed_ = true;
        if (dl_.running)
            end_download_locked(false);
    }
    cv_.notify_all();
}

// --- I/O thread ---

void ClipSync::on_ready()
{
    {
        std::lock_guard lk(mx_);
        ready_ = true;
        announce_ = true;
    }
    wake_ui_();
}

void ClipSync::on_remote_formats(const std::vector<ClipKind>& kinds)
{
    {
        std::lock_guard lk(mx_);
        if (closed_)
            return;
        remote_kinds_ = kinds;
        const uint64_t gen = ++remote_gen_;
        cache_.clear();
        remote_files_.clear();
        remote_top_.clear();
        list_request_.reset();
        if (dl_.running) {
            end_download_locked(false);  // for the previous clipboard
            cv_.notify_all();
        }
        list_state_ = ListState::None;
        if (has_kind(kinds, ClipKind::Files)) {
            if (cfg_.cache_dir.empty()) {
                list_state_ = ListState::Failed;
            } else {
                // the list says how many entries to offer here: fetched now
                list_state_ = ListState::Waiting;
                post_([this, gen](ClipLink& l) {
                    const auto id = l.request(ClipKind::Files);
                    bool wake = false;
                    {
                        std::lock_guard g(mx_);
                        if (gen != remote_gen_ || list_state_ != ListState::Waiting)
                            return;
                        if (id) {
                            list_request_ = id;
                        } else {
                            list_state_ = ListState::Failed;
                            wake = true;
                        }
                    }
                    if (wake)
                        wake_ui_();
                });
            }
        }
    }
    wake_ui_();
}

void ClipSync::on_data_request(uint64_t serial, ClipKind kind)
{
    {
        std::lock_guard lk(mx_);
        if (closed_)
            return;
        data_requests_.emplace_back(serial, kind);
    }
    wake_ui_();
}

void ClipSync::finish_slot(uint64_t token, std::optional<ClipData> d)
{
    const auto it = slots_.find(token);
    if (it == slots_.end())
        return;  // gave up waiting
    it->second.done = true;
    it->second.data = std::move(d);
    cv_.notify_all();
}

void ClipSync::on_data(uint64_t request, std::optional<ClipData> data)
{
    bool wake = false;
    {
        std::lock_guard lk(mx_);
        if (list_request_ && request == *list_request_) {
            list_request_.reset();
            wake = true;
            uint64_t total = 0;
            bool ok = data && data->kind == ClipKind::Files && !data->files.empty();
            for (const auto& f : ok ? data->files : std::vector<ClipFile>{}) {
                if (clip_safe_relative_path(f.path) != f.path) {
                    log("an unsafe file name");  // the decoder refuses them; checked again
                    ok = false;
                    break;
                }
                if (f.directory)
                    continue;
                if (!f.has_size) {
                    log("a file without its size");
                    ok = false;
                    break;
                }
                total += f.size;
                if (total > cfg_.max_download_bytes) {
                    log("files over the size limit");
                    ok = false;
                    break;
                }
            }
            if (ok) {
                remote_files_ = std::move(data->files);
                for (const auto& f : remote_files_) {
                    const std::string first = f.path.substr(0, f.path.find('/'));
                    if (std::find(remote_top_.begin(), remote_top_.end(), first) == remote_top_.end())
                        remote_top_.push_back(first);
                }
                list_state_ = ListState::Ready;
            } else {
                list_state_ = ListState::Failed;
            }
        } else {
            const auto it = slot_of_request_.find(request);
            if (it != slot_of_request_.end()) {
                const uint64_t token = it->second;
                slot_of_request_.erase(it);
                finish_slot(token, std::move(data));
            }
        }
    }
    if (wake)
        wake_ui_();
}

void ClipSync::on_file_contents_request(const FileContentsRequest& r)
{
    std::optional<Bytes> out;
    const uint32_t which = r.flags & (kFileContentsSize | kFileContentsRange);
    Served s;
    bool have = false;
    {
        std::lock_guard lk(mx_);
        if (closed_)
            return;
        if (r.index < served_.size()) {
            s = served_[r.index];
            have = true;
        }
    }
    if (have && !s.directory && (which == kFileContentsSize || which == kFileContentsRange)) {
        uint64_t size = 0;
        const FileH f = open_read(s.abs, &size);
        if (f != kNoFile) {
            if (which == kFileContentsSize) {
                Bytes b(8);
                for (int i = 0; i < 8; i++)
                    b[static_cast<size_t>(i)] = static_cast<uint8_t>(size >> (8 * i));
                out = std::move(b);
            } else if (r.position <= static_cast<uint64_t>(LLONG_MAX)) {  // beyond any file: refused
                const uint32_t want = std::min(r.requested, cfg_.max_serve_chunk);
                Bytes b(want);
                b.resize(read_at(f, r.position, b.data(), want));
                out = std::move(b);
            }
            close_file(f);
        }
    }
    const uint32_t id = r.stream_id;
    post_([id, out = std::move(out)](ClipLink& l) { l.provide_file_contents(id, out); });
}

void ClipSync::on_file_contents(uint32_t stream_id, std::optional<Bytes> data)
{
    std::lock_guard lk(mx_);
    if (!dl_.running || !dl_.on_wire || stream_id != dl_.stream_id || dl_.fd == kNoFile)
        return;  // nobody asked for it (any more)
    dl_.on_wire = false;
    const ClipFile& f = dl_.files[dl_.index];
    const uint64_t want = std::min<uint64_t>(cfg_.chunk_bytes, f.size - dl_.offset);
    if (!data || data->empty() || data->size() > want || !write_all(dl_.fd, data->data(), data->size())) {
        log("file contents failed: " + f.path);
        end_download_locked(false);
        return;
    }
    dl_.offset += data->size();
    dl_.progress_ms = now_ms();
    if (dl_.offset == f.size) {
        close_file(dl_.fd);
        dl_.fd = kNoFile;
        dl_.index++;
        if (!open_next_file_locked()) {
            log("cannot create " + (dl_.index < dl_.files.size() ? dl_.files[dl_.index].path : std::string()));
            end_download_locked(false);
            return;
        }
        if (dl_.index >= dl_.files.size()) {
            end_download_locked(true);
            return;
        }
    }
    const uint64_t gen = dl_.gen;
    post_([this, gen](ClipLink& l) {
        std::lock_guard g(mx_);
        if (dl_.running && dl_.gen == gen && !dl_.on_wire && dl_.fd != kNoFile)
            request_chunk_locked(l);
    });
}

bool ClipSync::start_download_locked(ClipLink& link)
{
    if (cfg_.cache_dir.empty() || !mkdirs(cfg_.cache_dir))
        return false;
    dl_.root = cfg_.cache_dir + "/" + std::to_string(self_pid()) + "-" + std::to_string(++g_dir_counter);
    if (!make_dir(dl_.root)) {
        dl_.root.clear();  // not ours to remove
        return false;
    }
    if (!open_root(dl_.root, &dl_.root_fd))
        return false;
    dl_.files = remote_files_;
    for (const auto& t : remote_top_)
        dl_.top.push_back(dl_.root + "/" + t);
    if (!open_next_file_locked())
        return false;
    if (dl_.index >= dl_.files.size()) {
        end_download_locked(true);  // only directories and empty files
        return true;
    }
    request_chunk_locked(link);
    return true;
}

// Creates directories and empty files up to the next file with contents,
// and opens that one. False on failure.
bool ClipSync::open_next_file_locked()
{
    while (dl_.index < dl_.files.size()) {
        const ClipFile& f = dl_.files[dl_.index];
        FileH fd = kNoFile;
        if (!create_below(dl_.root_fd, dl_.root, f, &fd))
            return false;
        if (f.directory || f.size == 0) {
            close_file(fd);
            dl_.index++;
            continue;
        }
        dl_.fd = fd;
        dl_.offset = 0;
        return true;
    }
    return true;
}

void ClipSync::request_chunk_locked(ClipLink& link)
{
    const ClipFile& f = dl_.files[dl_.index];
    FileContentsRequest r;
    r.stream_id = next_stream_id_++;
    r.index = static_cast<uint32_t>(dl_.index);
    r.flags = kFileContentsRange;
    r.position = dl_.offset;
    r.requested = static_cast<uint32_t>(std::min<uint64_t>(cfg_.chunk_bytes, f.size - dl_.offset));
    dl_.stream_id = r.stream_id;
    dl_.on_wire = true;
    dl_.progress_ms = now_ms();
    link.request_file_contents(r);
}

void ClipSync::end_download_locked(bool ok)
{
    close_file(dl_.fd);
    dl_.fd = kNoFile;
    close_root(&dl_.root_fd);
    dl_.running = false;
    dl_.on_wire = false;
    if (!ok) {
        dl_.failed = true;
        remove_tree(dl_.root);
        cv_.notify_all();
        return;
    }
    dl_.done = true;
    // the previous clipboard's stays too (a paste may still copy from it)
    done_dirs_.push_back(dl_.root);
    while (done_dirs_.size() > kKeepDone) {
        remove_tree(done_dirs_.front());
        done_dirs_.pop_front();
    }
    last_dir_ = dl_.root;
    log("received " + std::to_string(dl_.files.size()) + " file(s) in " + dl_.root);
    cv_.notify_all();
}

// --- UI thread ---

// the reader thread; `self` may be gone: used only with r->alive, under r->mx
void ClipSync::read_job(const std::shared_ptr<Reader>& r, ClipSync* self, const ReadJob& job)
{
    std::optional<ClipData> d;
    std::vector<ClipFile> files;
    std::vector<std::string> where;
    bool listed = false;
    if (!job.holds_ours) {
        if (job.kind == ClipKind::Files)
            listed = clip_list_local_files(job.local->file_paths(), &files, &where);
        else
            d = job.local->read(job.kind);
    }
    std::lock_guard rl(r->mx);
    if (!r->alive)
        return;
    if (job.kind == ClipKind::Files && !job.holds_ours) {
        std::vector<Served> served;
        if (listed) {
            served.reserve(where.size());
            for (size_t i = 0; i < where.size(); i++)
                served.push_back({where[i], files[i].directory});
            ClipData fd;
            fd.kind = ClipKind::Files;
            fd.files = std::move(files);
            d = std::move(fd);
        }
        std::lock_guard lk(self->mx_);
        self->served_ = std::move(served);
    }
    self->post_([serial = job.serial, d = std::move(d)](ClipLink& l) { l.provide(serial, d); });
}

void ClipSync::poll(LocalClipboard& local)
{
    std::deque<std::pair<uint64_t, ClipKind>> requests;
    bool ready = false;
    bool announce = false;
    std::optional<uint64_t> ours;
    {
        std::lock_guard lk(mx_);
        if (closed_)
            return;
        requests.swap(data_requests_);
        ready = ready_;
        announce = announce_;
        announce_ = false;
        ours = ours_count_;
    }
    const uint64_t count = local.change_count();
    const bool holds_ours = ours && count == *ours;

    // the server pastes ours: read on the reader thread, the application
    // that copied may take long or never answer (the UI goes on meanwhile)
    if (!requests.empty()) {
        {
            std::lock_guard lk(reader_->mx);
            for (const auto& req : requests)
                reader_->jobs.push_back({req.first, req.second, &local, holds_ours});
        }
        reader_->cv.notify_all();
        if (!reader_started_) {
            reader_started_ = true;
            std::thread([r = reader_, this] {
                std::unique_lock lk(r->mx);
                while (true) {
                    r->cv.wait(lk, [&] { return !r->alive || !r->jobs.empty(); });
                    if (!r->alive)
                        return;
                    const ReadJob job = r->jobs.front();
                    r->jobs.pop_front();
                    r->busy = true;
                    lk.unlock();
                    // the ClipSync may go meanwhile: read_job checks
                    read_job(r, this, job);
                    lk.lock();
                    r->busy = false;
                    r->cv.notify_all();
                }
            }).detach();
        }
    }

    // copied here: tell the server
    if (ready) {
        bool changed;
        {
            std::lock_guard lk(mx_);
            changed = announce || !seen_any_ || count != seen_count_;
            seen_any_ = true;
            seen_count_ = count;
        }
        if (changed && !holds_ours) {
            const std::vector<ClipKind> kinds = local.kinds();
            post_([kinds](ClipLink& l) { l.local_changed(kinds); });
            if (!kinds.empty()) {
                // ours wins over a server's clipboard not offered here yet
                std::lock_guard lk(mx_);
                offered_gen_ = remote_gen_;
            }
        }
    }

    // copied on the server: offer it here
    std::vector<ClipKind> kinds;
    size_t items = 0;
    {
        std::lock_guard lk(mx_);
        if (remote_gen_ == offered_gen_ || list_state_ == ListState::Waiting)
            return;
        offered_gen_ = remote_gen_;
        kinds = remote_kinds_;
        if (list_state_ != ListState::Ready)
            std::erase(kinds, ClipKind::Files);
        items = remote_top_.size();
    }
    std::optional<uint64_t> left;
    if (!kinds.empty())
        left = local.offer(kinds, items, this);
    else if (local.change_count() == ours.value_or(~0ull))
        left = local.clear();  // the server's is gone, and nothing replaces it
    if (left) {
        std::lock_guard lk(mx_);
        ours_count_ = left;
        seen_count_ = *left;
        seen_any_ = true;
    }
}

void ClipSync::detach(LocalClipboard& local)
{
    std::optional<uint64_t> ours;
    {
        std::lock_guard lk(mx_);
        ours = ours_count_;
        ours_count_.reset();
    }
    if (ours && local.change_count() == *ours)
        local.clear();
}

std::optional<ClipData> ClipSync::fetch(ClipKind kind)
{
    std::unique_lock lk(mx_);
    if (closed_ || kind == ClipKind::Files || !has_kind(remote_kinds_, kind))
        return std::nullopt;
    if (const auto c = cache_.find(kind); c != cache_.end())
        return c->second;
    const uint64_t gen = remote_gen_;
    const uint64_t token = next_token_++;
    slots_[token] = {};
    lk.unlock();
    post_([this, token, kind](ClipLink& l) {
        const auto id = l.request(kind);
        std::lock_guard g(mx_);
        if (!id)
            finish_slot(token, std::nullopt);
        else if (slots_.count(token))
            slot_of_request_[*id] = token;
    });
    lk.lock();
    cv_.wait_for(lk, std::chrono::milliseconds(cfg_.data_timeout_ms),
                 [&] { return closed_ || slots_[token].done; });
    Slot s = std::move(slots_[token]);
    slots_.erase(token);
    std::erase_if(slot_of_request_, [token](const auto& p) { return p.second == token; });
    if (!s.done) {
        log(std::string("the server does not answer for ") + clip_kind_name(kind));
        return std::nullopt;
    }
    if (s.data && s.data->kind != kind)
        s.data.reset();
    // kept for the next paste of the same; a big one (a picture) is asked
    // for again instead of kept for the session
    constexpr size_t kMaxCached = size_t{4} << 20;
    if (s.data && gen == remote_gen_ && s.data->text.size() + s.data->bytes.size() <= kMaxCached)
        cache_[kind] = *s.data;
    return s.data;
}

std::optional<std::vector<std::string>> ClipSync::fetch_files()
{
    std::unique_lock lk(mx_);
    if (closed_ || list_state_ != ListState::Ready)
        return std::nullopt;
    const uint64_t gen = remote_gen_;
    if (dl_.gen == gen && dl_.done)
        return dl_.top;
    if (!(dl_.gen == gen && dl_.running)) {
        if (dl_.running)
            end_download_locked(false);
        dl_ = Download{};
        dl_.gen = gen;
        dl_.running = true;
        dl_.progress_ms = now_ms();
        post_([this, gen](ClipLink& l) {
            std::lock_guard g(mx_);
            if (!dl_.running || dl_.gen != gen)
                return;
            if (!start_download_locked(l)) {
                log("cannot store the files in " + cfg_.cache_dir);
                end_download_locked(false);
            }
        });
    }
    for (;;) {
        cv_.wait_for(lk, std::chrono::milliseconds(std::min<uint32_t>(100, cfg_.chunk_timeout_ms)));
        if (closed_ || dl_.gen != gen || dl_.failed)
            return std::nullopt;
        if (dl_.done)
            return dl_.top;
        if (now_ms() - dl_.progress_ms > cfg_.chunk_timeout_ms) {
            log("the server does not send the files");
            end_download_locked(false);
            return std::nullopt;
        }
    }
}

}  // namespace urdpc
