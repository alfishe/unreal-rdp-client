// SPDX-License-Identifier: GPL-3.0-or-later
// Windows: urdpc.exe carries its manifest (src/app/urdpc.manifest): the
// process code page is UTF-8, so a host, a user name or a path given in
// UTF-8 on the command line arrives as UTF-8. Checked on urdpc.exe itself
// (its embedded manifest) and on this test, built with the same manifest.
// Windows before 10 1903 (Server 2016) ignores the setting: there
// tests/test_utf8_env.cpp's fallback does the work.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "check.h"

int main()
{
    // the build the system honours the manifest's code page from
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{sizeof v};
    if (auto f = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))
        f(&v);
    if (v.dwBuildNumber >= 18362)
        CHECK(GetACP() == CP_UTF8);
    else
        std::printf("build %lu: the manifest's code page not honoured, not checked\n", v.dwBuildNumber);
    HMODULE m = LoadLibraryExA(URDPC_EXE, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    CHECK(m != nullptr);
    if (m) {
        HRSRC r = FindResourceA(m, MAKEINTRESOURCEA(1), MAKEINTRESOURCEA(24));  // RT_MANIFEST, the exe's own
        CHECK(r != nullptr);
        if (r) {
            const char* p = static_cast<const char*>(LockResource(LoadResource(m, r)));
            const std::string manifest(p, SizeofResource(m, r));
            CHECK(manifest.find("<activeCodePage") != std::string::npos);
            CHECK(manifest.find(">UTF-8</activeCodePage>") != std::string::npos);
        }
        FreeLibrary(m);
    }
    return test::result();
}
