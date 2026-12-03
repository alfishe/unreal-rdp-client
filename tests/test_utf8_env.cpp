// SPDX-License-Identifier: GPL-3.0-or-later
// Strings from the system in UTF-8 where the process code page is not
// UTF-8 (app/utf8_env.h): Windows before 10 1903 ignores urdpc.exe's
// manifest, and this test is built without it, so on every Windows it runs
// with the system's ANSI code page. Non-ASCII environment values (the
// configuration directory, the password), arguments and file names (C
// runtime files, streams, std::filesystem, as the client's files are
// opened) must arrive as UTF-8.
#include "app/utf8_env.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "app/config.h"
#include "app/options.h"
#include "check.h"

using namespace urdpc;

namespace {

// e acute, CJK "middle", a Cyrillic letter: none in most ANSI code pages together
const wchar_t* const kWide = L"\u00e9\u4e2d\u0436";
const char* const kUtf8 = "\xc3\xa9\xe4\xb8\xad\xd0\xb6";

void test_env()
{
    CHECK(widen(kUtf8) == kWide && narrow(kWide) == kUtf8);
    _wputenv_s(L"URDPC_TEST_UTF8", kWide);
    CHECK(env_utf8("URDPC_TEST_UTF8") == std::string(kUtf8));
    _wputenv_s(L"URDPC_TEST_UTF8", L"");
    CHECK(!env_utf8("URDPC_TEST_UTF8"));
    // the configuration directory under a non-ASCII profile
    _wputenv_s(L"URDPC_CONFIG_DIR", L"");
    _wputenv_s(L"APPDATA", (std::wstring(L"C:\\Users\\") + kWide + L"\\AppData\\Roaming").c_str());
    CHECK(config_dir() == std::string("C:\\Users\\") + kUtf8 + "\\AppData\\Roaming\\urdpc");
    // the password from the environment
    _wputenv_s(L"URDPC_PASSWORD", kWide);
    Options o;
    const char* argv[] = {"urdpc", "host"};
    CHECK(parse_options(2, argv, &o) && o.password == kUtf8);
    _wputenv_s(L"URDPC_PASSWORD", L"");
}

void test_args(const std::wstring& self)
{
    // a child gets a non-ASCII argument; it prints what args_utf8 makes of it
    std::wstring cmd = L"\"" + self + L"\" child " + kWide;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    CHECK(CreatePipe(&rd, &wr, &sa, 0));
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    const bool started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CHECK(started);
    CloseHandle(wr);
    std::string out;
    char buf[256];
    DWORD n = 0;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n)
        out.append(buf, n);
    CloseHandle(rd);
    if (started) {
        WaitForSingleObject(pi.hProcess, 10000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    CHECK(out == std::string("<child><") + kUtf8 + ">");
    if (out != std::string("<child><") + kUtf8 + ">")
        std::printf("child printed [%s]\n", out.c_str());
}

void test_files()
{
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring wdir = std::wstring(tmp) + L"urdpc-utf8-" + std::to_wstring(GetCurrentProcessId()) + L"-" + kWide;
    const std::string dir = narrow(wdir);
    CHECK(CreateDirectoryW(wdir.c_str(), nullptr));
    // written through the C runtime, found under its UTF-16 name
    FILE* f = std::fopen((dir + "\\a.txt").c_str(), "w");
    CHECK(f != nullptr);
    if (f) {
        std::fputs("one", f);
        std::fclose(f);
    }
    CHECK(GetFileAttributesW((wdir + L"\\a.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    // read back as a stream (configuration, known hosts)
    std::ifstream in(dir + "\\a.txt");
    std::string s;
    std::getline(in, s);
    CHECK(s == "one");
    in.close();
    // std::filesystem from a UTF-8 std::string, as the private files are replaced
    std::error_code ec;
    std::filesystem::rename(std::filesystem::path(dir + "\\a.txt"), std::filesystem::path(dir + "\\b.txt"), ec);
    CHECK(!ec);
    CHECK(GetFileAttributesW((wdir + L"\\b.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    std::ofstream out(dir + "\\" + kUtf8 + ".txt");
    out << "two";
    out.close();
    CHECK(GetFileAttributesW((wdir + L"\\" + kWide + L".txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    CHECK(std::filesystem::remove_all(std::filesystem::path(dir), ec) == 3 && !ec);
    CHECK(GetFileAttributesW(wdir.c_str()) == INVALID_FILE_ATTRIBUTES);
}

}  // namespace

int main(int argc, char** argv)
{
    use_utf8_file_names();
    if (argc >= 2 && std::strcmp(argv[1], "child") == 0) {
        const std::vector<std::string> a = args_utf8(argc, argv);
        for (size_t i = 1; i < a.size(); i++)
            std::printf("<%s>", a[i].c_str());
        return 0;
    }
    std::printf("ANSI code page %u\n", GetACP());
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 2);
    test_env();
    test_args(self);
    test_files();
    return test::result();
}
