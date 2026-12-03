// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/utf8_env.h"

#include <clocale>
#include <cstdlib>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace urdpc {

#if defined(_WIN32)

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

void use_utf8_file_names()
{
    if (GetACP() != CP_UTF8)
        std::setlocale(LC_CTYPE, ".UTF-8");
}

std::optional<std::string> env_utf8(const char* name)
{
    const wchar_t* v = _wgetenv(widen(name).c_str());
    if (!v)
        return std::nullopt;
    return narrow(v);
}

std::vector<std::string> args_utf8(int argc, char** argv)
{
    int n = 0;
    wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!w)
        return {argv, argv + argc};
    std::vector<std::string> out;
    for (int i = 0; i < n; i++)
        out.push_back(narrow(w[i]));
    LocalFree(w);
    return out;
}

#else

void use_utf8_file_names() {}

std::optional<std::string> env_utf8(const char* name)
{
    const char* v = std::getenv(name);
    if (!v)
        return std::nullopt;
    return std::string(v);
}

std::vector<std::string> args_utf8(int argc, char** argv)
{
    return {argv, argv + argc};
}

#endif

}  // namespace urdpc
