// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/launcher.h"
#include "app/session_phase.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <cstdio>
#include <cstdlib>
#include <windows.h>

#include <filesystem>
#include <string>
#include <vector>

namespace urdpc {

namespace {

std::wstring widen(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string last_error_text()
{
    wchar_t* text = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, GetLastError(), 0, reinterpret_cast<wchar_t*>(&text), 0, nullptr);
    std::wstring w(text ? text : L"", n);
    LocalFree(text);
    while (!w.empty() && (w.back() == L'\n' || w.back() == L'\r' || w.back() == L' ' || w.back() == L'.'))
        w.pop_back();
    return narrow(w);
}

// this process's environment without URDPC_PASSWORD, as CreateProcessW
// takes it, and `extra` (NAME=VALUE) added
std::vector<wchar_t> environment_without_password(const std::wstring& extra)
{
    std::vector<wchar_t> block;
    wchar_t* env = GetEnvironmentStringsW();
    for (const wchar_t* e = env; e && *e; e += wcslen(e) + 1) {
        if (_wcsnicmp(e, L"URDPC_PASSWORD=", 15) == 0 || _wcsnicmp(e, L"URDPC_PHASE_FILE=", 17) == 0)
            continue;
        block.insert(block.end(), e, e + wcslen(e) + 1);
    }
    if (!extra.empty())
        block.insert(block.end(), extra.c_str(), extra.c_str() + extra.size() + 1);
    if (env)
        FreeEnvironmentStringsW(env);
    block.push_back(L'\0');
    if (block.size() == 1)
        block.push_back(L'\0');
    return block;
}

}  // namespace

ManagerLock::~ManagerLock()
{
    if (file_)
        CloseHandle(static_cast<HANDLE>(file_));
}

// The lock on a byte far past the pid, so the pid stays readable to others
// (Windows' locks are mandatory: a locked range cannot be read)
bool ManagerLock::take(const std::string& path, int64_t* holder)
{
    if (holder)
        *holder = 0;
    std::error_code ec;
    const std::filesystem::path p(widen(path));
    if (p.has_parent_path())
        std::filesystem::create_directories(p.parent_path(), ec);
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return true;
    OVERLAPPED at{};
    at.Offset = 0;
    at.OffsetHigh = 1;  // 4 GiB in: never part of the file's text
    if (!LockFileEx(f, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at)) {
        const DWORD e = GetLastError();
        char buf[32] = {};
        DWORD n = 0;
        if (holder && ReadFile(f, buf, sizeof buf - 1, &n, nullptr) && n > 0)
            *holder = std::strtoll(buf, nullptr, 10);
        CloseHandle(f);
        return e != ERROR_LOCK_VIOLATION && e != ERROR_IO_PENDING;
    }
    const std::string pid = std::to_string(GetCurrentProcessId()) + "\n";
    DWORD n = 0;
    SetFilePointer(f, 0, nullptr, FILE_BEGIN);
    WriteFile(f, pid.data(), static_cast<DWORD>(pid.size()), &n, nullptr);
    SetEndOfFile(f);
    if (file_)
        CloseHandle(static_cast<HANDLE>(file_));
    file_ = f;
    return true;
}

std::string self_path()
{
    std::wstring p(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, p.data(), static_cast<DWORD>(p.size()));
        if (n == 0)
            return {};
        if (n < p.size()) {
            p.resize(n);
            return narrow(p);
        }
        p.resize(p.size() * 2);
    }
}

std::string quote_windows_arg(const std::string& arg)
{
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos)
        return arg;
    std::string out = "\"";
    size_t backslashes = 0;
    for (const char c : arg) {
        if (c == '\\') {
            backslashes++;
            continue;
        }
        // backslashes before a quote are doubled, and the quote escaped
        out.append(c == '"' ? backslashes * 2 + 1 : backslashes, '\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, '\\');  // before the closing quote
    out.push_back('"');
    return out;
}

WinLauncher::~WinLauncher()
{
    for (const auto& [pid, h] : procs_)
        CloseHandle(h);
}

std::optional<int64_t> WinLauncher::start(const std::vector<std::string>& args, const std::string& log_path,
                                          std::string* error)
{
    std::error_code ec;
    const std::filesystem::path lp(widen(log_path));
    if (lp.has_parent_path())
        std::filesystem::create_directories(lp.parent_path(), ec);

    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE log = CreateFileW(lp.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    if (log == INVALID_HANDLE_VALUE || nul == INVALID_HANDLE_VALUE) {
        if (error)
            *error = "Could not open the log " + log_path + ": " + last_error_text();
        if (log != INVALID_HANDLE_VALUE)
            CloseHandle(log);
        if (nul != INVALID_HANDLE_VALUE)
            CloseHandle(nul);
        return std::nullopt;
    }
    // only these two handles are inherited
    HANDLE handles[2] = {nul, log};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> attrs(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    bool ok = InitializeProcThreadAttributeList(list, 1, 0, &size) &&
              UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof handles, nullptr,
                                        nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = log;
    si.StartupInfo.hStdError = log;
    si.lpAttributeList = list;
    std::string cmd = quote_windows_arg(program_);
    for (const auto& a : args)
        cmd += " " + quote_windows_arg(a);
    std::wstring wcmd = widen(cmd);
    const std::wstring wprogram = widen(program_);
    // where it writes its phase for the manager (app/session_phase.h)
    std::remove(phase_file_for_log(log_path).c_str());
    std::vector<wchar_t> env =
        environment_without_password(widen(std::string(kPhaseFileEnv) + "=" + phase_file_for_log(log_path)));
    PROCESS_INFORMATION pi{};
    // a console of its own, not shown; its own process group (our Ctrl+C
    // is not its)
    ok = ok && CreateProcessW(wprogram.c_str(), wcmd.data(), nullptr, nullptr, TRUE,
                              CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT |
                                  EXTENDED_STARTUPINFO_PRESENT,
                              env.data(), nullptr, &si.StartupInfo, &pi);
    const std::string why = ok ? std::string() : last_error_text();
    DeleteProcThreadAttributeList(list);
    CloseHandle(log);
    CloseHandle(nul);
    if (!ok) {
        if (error)
            *error = "Could not start " + program_ + ": " + why;
        return std::nullopt;
    }
    CloseHandle(pi.hThread);
    procs_[pi.dwProcessId] = pi.hProcess;
    return static_cast<int64_t>(pi.dwProcessId);
}

namespace {

// WM_CLOSE to the process's top windows (as a click on their close button);
// how many got it
int close_windows(DWORD pid)
{
    struct Close
    {
        DWORD pid;
        int sent;
    } c{pid, 0};
    EnumWindows(
        [](HWND w, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Close*>(lp);
            DWORD owner = 0;
            GetWindowThreadProcessId(w, &owner);
            if (owner == c->pid && IsWindowVisible(w) && !GetWindow(w, GW_OWNER) &&
                PostMessageW(w, WM_CLOSE, 0, 0))
                c->sent++;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&c));
    return c.sent;
}

}  // namespace

void WinLauncher::stop(int64_t handle)
{
    const auto it = procs_.find(handle);
    if (it == procs_.end())
        return;
    if (close_windows(static_cast<DWORD>(handle)) == 0) {
        killed_.insert(handle);
        TerminateProcess(it->second, 1);
    }
}

void WinLauncher::stop_other(int64_t pid)
{
    if (pid > 0)
        close_windows(static_cast<DWORD>(pid));
}

std::vector<SessionLauncher::Ended> WinLauncher::reap()
{
    std::vector<Ended> ended;
    for (auto it = procs_.begin(); it != procs_.end();) {
        if (WaitForSingleObject(it->second, 0) != WAIT_OBJECT_0) {
            ++it;
            continue;
        }
        DWORD code = 0;
        GetExitCodeProcess(it->second, &code);
        const bool killed = killed_.erase(it->first) > 0;
        ended.push_back({it->first, killed ? -1 : static_cast<int>(code)});
        CloseHandle(it->second);
        it = procs_.erase(it);
    }
    return ended;
}

}  // namespace urdpc
