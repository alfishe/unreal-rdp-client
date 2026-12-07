// SPDX-License-Identifier: GPL-3.0-or-later
// urdpc's icon on every system (assets/icons, tools/icon-generator):
// the files have every size they claim, and the build put the icon where
// each system looks for it: macOS the bundle's Contents/Resources named by
// Info.plist, Windows urdpc.exe's icon resource 1, Linux urdpc.desktop and
// the window icon compiled in.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "check.h"
#include "urdpc-48.rgba.h"

namespace {

std::vector<uint8_t> read_file(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

uint32_t be32(const uint8_t* p)
{
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

uint32_t le32(const uint8_t* p)
{
    return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0];
}

// a PNG's width and height, 0 if it is not one
std::pair<uint32_t, uint32_t> png_size(const uint8_t* p, size_t n)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (n < 24 || std::memcmp(p, sig, 8) != 0 || std::memcmp(p + 12, "IHDR", 4) != 0)
        return {0, 0};
    return {be32(p + 16), be32(p + 20)};
}

const std::string kIcons = URDPC_ICONS_DIR;

void test_pngs()
{
    for (int px : {16, 20, 22, 24, 32, 40, 48, 64, 96, 128, 256, 512, 1024}) {
        const auto f = read_file(kIcons + "/png/urdpc-" + std::to_string(px) + ".png");
        const auto [w, h] = png_size(f.data(), f.size());
        CHECK(w == uint32_t(px) && h == uint32_t(px));
    }
}

void test_icns()
{
    const auto f = read_file(kIcons + "/urdpc.icns");
    CHECK(f.size() > 8 && std::memcmp(f.data(), "icns", 4) == 0 && be32(f.data() + 4) == f.size());
    struct Want { const char* type; uint32_t px; bool seen; };
    std::vector<Want> want = {{"icp4", 16, false}, {"icp5", 32, false}, {"ic07", 128, false}, {"ic08", 256, false},
                              {"ic09", 512, false}, {"ic10", 1024, false}, {"ic11", 32, false}, {"ic12", 64, false},
                              {"ic13", 256, false}, {"ic14", 512, false}};
    for (size_t pos = 8; pos + 8 <= f.size();) {
        const uint32_t len = be32(f.data() + pos + 4);
        CHECK(len >= 8 && pos + len <= f.size());
        if (len < 8 || pos + len > f.size())
            break;
        const auto [w, h] = png_size(f.data() + pos + 8, len - 8);
        for (auto& x : want)
            if (std::memcmp(f.data() + pos, x.type, 4) == 0)
                x.seen = w == x.px && h == x.px;
        pos += len;
    }
    for (const auto& x : want)
        CHECK(x.seen);
}

void test_ico()
{
    const auto f = read_file(kIcons + "/urdpc.ico");
    CHECK(f.size() > 6 && f[2] == 1 && f[3] == 0);  // type 1: icon
    const unsigned n = f.size() > 6 ? f[4] | f[5] << 8 : 0;
    CHECK(n >= 8);
    bool has16 = false, has256 = false;
    for (unsigned i = 0; i < n && 6 + 16 * (i + 1) <= f.size(); i++) {
        const uint8_t* e = f.data() + 6 + 16 * i;
        const uint32_t px = e[0] ? e[0] : 256, len = le32(e + 8), off = le32(e + 12);
        CHECK(off + len <= f.size());
        if (off + len > f.size())
            continue;
        const auto [w, h] = png_size(f.data() + off, len);
        CHECK(w == px && h == px);
        has16 = has16 || px == 16;
        has256 = has256 || px == 256;
    }
    CHECK(has16 && has256);
}

void test_window_icon()
{
    // the 48 px picture: transparent corners (the rounded square), opaque middle
    CHECK(kAppIconWidth == 48 && kAppIconHeight == 48);
    CHECK(sizeof kAppIconRgba == 48u * 48u * 4u);
    CHECK(kAppIconRgba[3] == 0);
    CHECK(kAppIconRgba[(24 * 48 + 24) * 4 + 3] == 255);
}

void test_desktop_file()
{
    const auto f = read_file(URDPC_DESKTOP_FILE);
    const std::string s(f.begin(), f.end());
    CHECK(s.find("\nIcon=urdpc\n") != std::string::npos);
    CHECK(s.find("\nExec=urdpc") != std::string::npos);
    // the windows' app id (src/app/sdl_hints.cpp) finds this file
    CHECK(s.find("\nStartupWMClass=urdpc\n") != std::string::npos);
}

void test_installed_place()
{
#if defined(__APPLE__) && defined(URDPC_BUNDLE)
    const auto plist = read_file(std::string(URDPC_BUNDLE) + "/Contents/Info.plist");
    const std::string p(plist.begin(), plist.end());
    const auto k = p.find("<key>CFBundleIconFile</key>");
    CHECK(k != std::string::npos && p.find("<string>urdpc</string>", k) == p.find("<string>", k));
    CHECK(read_file(std::string(URDPC_BUNDLE) + "/Contents/Resources/urdpc.icns") == read_file(kIcons + "/urdpc.icns"));
    // all of it readable by everyone, whatever the builder's umask: a bundle
    // copied to /Applications with an unreadable Resources shows no icon
    // and Finder takes it for a folder
    int checked = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(URDPC_BUNDLE)) {
        const auto perm = e.symlink_status().permissions();
        using P = std::filesystem::perms;
        const bool dir = e.is_directory() && !e.is_symlink();
        const bool ok = (perm & P::others_read) != P::none && (perm & P::group_read) != P::none &&
                        (!dir || ((perm & P::others_exec) != P::none && (perm & P::group_exec) != P::none));
        if (!ok)
            std::printf("not readable by all: %s\n", e.path().string().c_str());
        CHECK(ok || e.is_symlink());
        checked++;
    }
    CHECK(checked > 3);
#elif defined(_WIN32) && defined(URDPC_EXE)
    HMODULE m = LoadLibraryExA(URDPC_EXE, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    CHECK(m != nullptr);
    if (m) {
        // resource 1, as an icon group with the .ico's pictures (RT_GROUP_ICON)
        HRSRC r = FindResourceA(m, MAKEINTRESOURCEA(1), MAKEINTRESOURCEA(14));
        CHECK(r != nullptr);
        if (r) {
            const auto* g = static_cast<const uint8_t*>(LockResource(LoadResource(m, r)));
            CHECK(g && (g[4] | g[5] << 8) >= 8);
        }
        HICON big = static_cast<HICON>(LoadImageA(m, MAKEINTRESOURCEA(1), IMAGE_ICON, 256, 256, 0));
        CHECK(big != nullptr);
        if (big)
            DestroyIcon(big);
        FreeLibrary(m);
    }
#else
    std::printf("no application built here: its icon's place not checked\n");
#endif
}

}  // namespace

int main()
{
    test_pngs();
    test_icns();
    test_ico();
    test_window_icon();
    test_desktop_file();
    test_installed_place();
    return test::result();
}
