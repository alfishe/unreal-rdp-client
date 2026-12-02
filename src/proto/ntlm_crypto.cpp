// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/ntlm_crypto.h"

#include <mbedtls/md.h>
#include <mbedtls/md5.h>
#include <mbedtls/sha256.h>

#include <cstring>

namespace urdpc {

namespace {

uint32_t rotl(uint32_t x, int s) { return (x << s) | (x >> (32 - s)); }

void md4_block(uint32_t h[4], const uint8_t* p)
{
    uint32_t x[16];
    for (int i = 0; i < 16; ++i)
        x[i] = static_cast<uint32_t>(p[4 * i]) | static_cast<uint32_t>(p[4 * i + 1]) << 8 |
               static_cast<uint32_t>(p[4 * i + 2]) << 16 | static_cast<uint32_t>(p[4 * i + 3]) << 24;
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    auto f = [](uint32_t u, uint32_t v, uint32_t w) { return (u & v) | (~u & w); };
    auto g = [](uint32_t u, uint32_t v, uint32_t w) { return (u & v) | (u & w) | (v & w); };
    auto hh = [](uint32_t u, uint32_t v, uint32_t w) { return u ^ v ^ w; };
    static const int r1[4] = {3, 7, 11, 19};
    for (int i = 0; i < 16; ++i) {
        const uint32_t t = rotl(a + f(b, c, d) + x[i], r1[i % 4]);
        a = d, d = c, c = b, b = t;
    }
    static const int r2[4] = {3, 5, 9, 13};
    for (int i = 0; i < 16; ++i) {
        const int k = (i % 4) * 4 + i / 4;
        const uint32_t t = rotl(a + g(b, c, d) + x[k] + 0x5A827999u, r2[i % 4]);
        a = d, d = c, c = b, b = t;
    }
    static const int r3[4] = {3, 9, 11, 15};
    static const int o3[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    for (int i = 0; i < 16; ++i) {
        const uint32_t t = rotl(a + hh(b, c, d) + x[o3[i]] + 0x6ED9EBA1u, r3[i % 4]);
        a = d, d = c, c = b, b = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d;
    wipe(x, sizeof x);
}

}  // namespace

Digest16 md4(ByteView data)
{
    uint32_t h[4] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};
    size_t i = 0;
    for (; i + 64 <= data.size(); i += 64)
        md4_block(h, data.data() + i);
    uint8_t tail[128] = {};
    const size_t rest = data.size() - i;
    if (rest)
        std::memcpy(tail, data.data() + i, rest);
    tail[rest] = 0x80;
    const size_t blocks = rest + 1 + 8 <= 64 ? 1 : 2;
    const uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
    for (int k = 0; k < 8; ++k)
        tail[blocks * 64 - 8 + k] = static_cast<uint8_t>(bits >> (8 * k));
    for (size_t b = 0; b < blocks; ++b)
        md4_block(h, tail + 64 * b);
    wipe(tail, sizeof tail);
    Digest16 out;
    for (int k = 0; k < 4; ++k)
        for (int j = 0; j < 4; ++j)
            out[4 * k + j] = static_cast<uint8_t>(h[k] >> (8 * j));
    return out;
}

Digest16 md5(ByteView data)
{
    Digest16 out{};
    mbedtls_md5(data.data(), data.size(), out.data());
    return out;
}

Digest16 hmac_md5(ByteView key, ByteView data)
{
    Digest16 out{};
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_MD5), key.data(), key.size(), data.data(), data.size(),
                    out.data());
    return out;
}

std::array<uint8_t, 32> sha256(ByteView data)
{
    std::array<uint8_t, 32> out{};
    mbedtls_sha256(data.data(), data.size(), out.data(), 0);
    return out;
}

Rc4::Rc4(ByteView key)
{
    for (int k = 0; k < 256; ++k)
        s_[k] = static_cast<uint8_t>(k);
    uint8_t j = 0;
    for (int k = 0; k < 256; ++k) {
        j = static_cast<uint8_t>(j + s_[k] + key[k % key.size()]);
        std::swap(s_[k], s_[j]);
    }
}

void Rc4::apply(uint8_t* p, size_t n)
{
    for (size_t k = 0; k < n; ++k) {
        i_ = static_cast<uint8_t>(i_ + 1);
        j_ = static_cast<uint8_t>(j_ + s_[i_]);
        std::swap(s_[i_], s_[j_]);
        p[k] ^= s_[static_cast<uint8_t>(s_[i_] + s_[j_])];
    }
}

void wipe(void* p, size_t n)
{
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--)
        *v++ = 0;
}

}  // namespace urdpc
