// SPDX-License-Identifier: GPL-3.0-or-later
// Tiny test helpers: no framework dependency.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "proto/buffer.h"

namespace test {

// stdout line by line even into ctest's pipe: a test killed at its TIMEOUT
// (a driver that never returns) shows its last line, the stage it hung at.
// Windows' C runtime buffers _IOLBF fully: unbuffered there.
inline const bool stdout_by_line = [] {
#ifdef _WIN32
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#else
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
#endif
    return true;
}();

inline int& failures()
{
    static int n = 0;
    return n;
}

inline std::string hexs(urdpc::ByteView b)
{
    std::string s;
    char buf[4];
    for (uint8_t c : b) {
        std::snprintf(buf, sizeof(buf), "%02x", c);
        s += buf;
    }
    return s;
}

inline urdpc::Bytes from_hex(const char* h)
{
    urdpc::Bytes b;
    unsigned v = 0;
    int n = 0;
    for (const char* p = h; *p; p++) {
        int d;
        if (*p >= '0' && *p <= '9')
            d = *p - '0';
        else if (*p >= 'a' && *p <= 'f')
            d = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F')
            d = *p - 'A' + 10;
        else
            continue;
        v = v << 4 | static_cast<unsigned>(d);
        if (++n == 2) {
            b.push_back(static_cast<uint8_t>(v));
            v = 0;
            n = 0;
        }
    }
    return b;
}

inline int result()
{
    if (failures())
        std::printf("%d check(s) failed\n", failures());
    else
        std::printf("ok\n");
    return failures() ? 1 : 0;
}

// Deterministic pseudo random bytes (xorshift).
inline urdpc::Bytes random_bytes(size_t n, uint32_t seed)
{
    urdpc::Bytes b(n);
    uint32_t x = seed ? seed : 1;
    for (auto& c : b) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        c = static_cast<uint8_t>(x);
    }
    return b;
}

}  // namespace test

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::printf("%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
            test::failures()++;                                                 \
        }                                                                       \
    } while (0)

#define CHECK_EQ(a, b)                                                                     \
    do {                                                                                   \
        const auto va_ = (a);                                                              \
        const auto vb_ = (b);                                                              \
        if (!(va_ == vb_)) {                                                               \
            std::printf("%s:%d: CHECK_EQ(%s, %s) failed: %lld vs %lld\n", __FILE__, __LINE__, \
                        #a, #b, static_cast<long long>(va_), static_cast<long long>(vb_));  \
            test::failures()++;                                                            \
        }                                                                                  \
    } while (0)

#define CHECK_BYTES(a, b)                                                                     \
    do {                                                                                      \
        const auto& ra_ = (a);                                                                \
        const auto& rb_ = (b);                                                                \
        const urdpc::Bytes va_(std::begin(ra_), std::end(ra_));                               \
        const urdpc::Bytes vb_(std::begin(rb_), std::end(rb_));                               \
        if (va_ != vb_) {                                                                     \
            std::printf("%s:%d: bytes differ\n  got  %s\n  want %s\n", __FILE__, __LINE__,      \
                        test::hexs(va_).c_str(), test::hexs(vb_).c_str());                    \
            test::failures()++;                                                               \
        }                                                                                     \
    } while (0)
