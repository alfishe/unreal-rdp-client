// SPDX-License-Identifier: GPL-3.0-or-later
// TLS's bulk cipher (AES-GCM) runs on the CPU's AES instructions where it
// has them: AES-NI and PCLMULQDQ on x86-64 (MSVC: through intrinsics), the
// ARMv8 crypto extension on arm64; the table code where there are none.
// Checked against the CPU's own report. A build that lost them (a compiler,
// a configuration) is several times slower: with the argument "rate" the
// speed is checked too, a test of its own (crypto_rate, label timing). That
// the bulk path below is taken: test_crypto_bulk.cpp, without a clock.
//
// On x86-64 whole groups of eight blocks take our bulk path
// (3rdparty/mbedtls/library/gcm_x86_bulk.c); every way into it is checked
// against a plain reference GCM written from the specification (NIST SP
// 800-38D): key sizes, lengths around the group size, additional data, IVs
// of 12 bytes and others (counters anywhere), data fed in pieces, in place.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "check.h"
#include "mbedtls/aes.h"
#include "mbedtls/gcm.h"

#include "aesce.h"
#include "aesni.h"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

namespace {

// does the CPU say it has AES and carry-less multiplication?
bool cpu_has_aes()
{
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    int r[4];
    __cpuid(r, 1);
    return (r[2] & (1 << 25)) && (r[2] & (1 << 1));
#elif defined(__x86_64__) || defined(__i386__)
    unsigned a, b, c, d;
    return __get_cpuid(1, &a, &b, &c, &d) && (c & bit_AES) && (c & bit_PCLMUL);
#elif defined(__aarch64__) && defined(__APPLE__)
    return true;  // every Apple arm64 CPU
#else
    return false;  // not known here: not checked
#endif
}

// whether mbedTLS's AES and GHASH take the CPU's instructions
bool mbedtls_accelerated()
{
#if defined(MBEDTLS_AESNI_HAVE_CODE)
    return mbedtls_aesni_has_support(MBEDTLS_AESNI_AES) && mbedtls_aesni_has_support(MBEDTLS_AESNI_CLMUL);
#elif defined(MBEDTLS_AESCE_HAVE_CODE)
    return MBEDTLS_AESCE_HAS_SUPPORT();
#else
    return false;
#endif
}

// AES-256-GCM over `mb` MB, the fastest of them in MB/s (one alone takes
// about a millisecond: some run undisturbed on a busy machine too); the tag
// checked by decrypting
double gcm_rate(size_t mb)
{
    const unsigned char key[32] = {1, 2, 3};
    const unsigned char iv[12] = {4, 5, 6};
    std::vector<unsigned char> in(1u << 20, 0x5a), out(in.size()), back(in.size());
    unsigned char tag[16];
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    CHECK(mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key, 256) == 0);
    double best = 1e9;
    for (size_t i = 0; i < mb; i++) {
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, in.size(), iv, sizeof iv, nullptr, 0, in.data(),
                                        out.data(), sizeof tag, tag) == 0);
        best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
    CHECK(mbedtls_gcm_auth_decrypt(&g, out.size(), iv, sizeof iv, nullptr, 0, tag, sizeof tag, out.data(),
                                   back.data()) == 0);
    CHECK(back == in);
    mbedtls_gcm_free(&g);
    return 1 / best;
}

using Bytes = std::vector<unsigned char>;

// --- the reference: SP 800-38D as written, a bit at a time ---

void ref_mul(unsigned char x[16], const unsigned char h[16])
{
    unsigned char z[16] = {}, v[16];
    std::memcpy(v, h, 16);
    for (int i = 0; i < 128; i++) {
        if (x[i / 8] & (0x80 >> (i % 8)))
            for (int j = 0; j < 16; j++)
                z[j] ^= v[j];
        const bool lsb = v[15] & 1;
        for (int j = 15; j > 0; j--)
            v[j] = static_cast<unsigned char>((v[j] >> 1) | (v[j - 1] << 7));
        v[0] >>= 1;
        if (lsb)
            v[0] ^= 0xE1;
    }
    std::memcpy(x, z, 16);
}

void ref_ghash(unsigned char y[16], const unsigned char h[16], const Bytes& data)
{
    for (size_t i = 0; i < data.size(); i += 16) {
        for (size_t j = 0; j < 16 && i + j < data.size(); j++)
            y[j] ^= data[i + j];
        ref_mul(y, h);
    }
}

void put64(unsigned char* p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = static_cast<unsigned char>(v >> (56 - 8 * i));
}

// ciphertext and a 16-byte tag
std::pair<Bytes, Bytes> ref_gcm(const Bytes& key, const Bytes& iv, const Bytes& aad, const Bytes& pt)
{
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key.data(), static_cast<unsigned>(key.size() * 8));
    unsigned char h[16] = {}, j0[16] = {};
    mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, h, h);
    if (iv.size() == 12) {
        std::memcpy(j0, iv.data(), 12);
        j0[15] = 1;
    } else {
        ref_ghash(j0, h, iv);
        unsigned char len[16] = {};
        put64(len + 8, iv.size() * 8);
        ref_ghash(j0, h, Bytes(len, len + 16));
    }
    Bytes ct(pt.size());
    unsigned char ctr[16], ks[16];
    std::memcpy(ctr, j0, 16);
    for (size_t i = 0; i < pt.size(); i += 16) {
        for (int j = 15; j >= 12; j--)  // inc32
            if (++ctr[j])
                break;
        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, ctr, ks);
        for (size_t j = 0; j < 16 && i + j < pt.size(); j++)
            ct[i + j] = pt[i + j] ^ ks[j];
    }
    unsigned char s[16] = {};
    ref_ghash(s, h, aad);
    ref_ghash(s, h, ct);
    unsigned char len[16];
    put64(len, aad.size() * 8);
    put64(len + 8, pt.size() * 8);
    ref_ghash(s, h, Bytes(len, len + 16));
    mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, j0, ks);
    Bytes tag(16);
    for (int j = 0; j < 16; j++)
        tag[j] = s[j] ^ ks[j];
    mbedtls_aes_free(&aes);
    return {ct, tag};
}

// mbedTLS's GCM, the data given in the pieces `cuts` makes (offsets), in
// place or not
std::pair<Bytes, Bytes> lib_gcm(int mode, const Bytes& key, const Bytes& iv, const Bytes& aad, const Bytes& in,
                                const std::vector<size_t>& cuts, bool in_place, size_t misalign)
{
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    CHECK(mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key.data(), static_cast<unsigned>(key.size() * 8)) == 0);
    CHECK(mbedtls_gcm_starts(&g, mode, iv.data(), iv.size()) == 0);
    CHECK(mbedtls_gcm_update_ad(&g, aad.data(), aad.size()) == 0);
    // misaligned buffers: the bulk path loads and stores unaligned
    Bytes src(in.size() + misalign + 1), dst(in.size() + misalign + 1);
    std::memcpy(src.data() + misalign, in.data(), in.size());
    unsigned char* ip = src.data() + misalign;
    unsigned char* op = in_place ? ip : dst.data() + misalign;
    size_t at = 0;
    std::vector<size_t> all = cuts;
    all.push_back(in.size());
    for (size_t c : all) {
        if (c < at || c > in.size())
            continue;
        size_t n = 0;
        CHECK(mbedtls_gcm_update(&g, ip + at, c - at, op + at, c - at, &n) == 0 && n == c - at);
        at = c;
    }
    Bytes tag(16);
    size_t n = 0;
    CHECK(mbedtls_gcm_finish(&g, nullptr, 0, &n, tag.data(), tag.size()) == 0);
    mbedtls_gcm_free(&g);
    return {Bytes(op, op + in.size()), tag};
}

void test_against_reference()
{
    std::mt19937 rng(7);
    auto bytes = [&](size_t n) {
        Bytes b(n);
        for (auto& x : b)
            x = static_cast<unsigned char>(rng());
        return b;
    };
    // lengths around groups of 128 bytes, and long runs of them
    std::vector<size_t> lengths;
    for (size_t n = 0; n <= 300; n++)
        lengths.push_back(n);
    for (size_t n : {383u, 384u, 385u, 1023u, 1024u, 1040u, 4096u, 16384u, 16400u})
        lengths.push_back(n);
    int bad = 0, runs = 0;
    for (size_t len : lengths) {
        for (size_t key_len : {16u, 24u, 32u}) {
            if (len > 300 && key_len == 24)
                continue;
            const Bytes key = bytes(key_len);
            // a 12-byte IV (counters from 2), or another length (counters anywhere)
            const Bytes iv = bytes(rng() % 3 ? 12 : 1 + rng() % 40);
            const Bytes aad = bytes(rng() % 4 ? rng() % 40 : 0);
            const Bytes pt = bytes(len);
            const auto ref = ref_gcm(key, iv, aad, pt);
            // whole, in random pieces, in place, misaligned
            std::vector<size_t> cuts;
            const int pieces = static_cast<int>(rng() % 4);
            for (int i = 0; i < pieces && len; i++)
                cuts.push_back(rng() % (len + 1));
            std::sort(cuts.begin(), cuts.end());
            const bool in_place = rng() % 2;
            const size_t mis = rng() % 16;
            const auto enc = lib_gcm(MBEDTLS_GCM_ENCRYPT, key, iv, aad, pt, cuts, in_place, mis);
            const auto dec = lib_gcm(MBEDTLS_GCM_DECRYPT, key, iv, aad, ref.first, cuts, !in_place, 15 - mis);
            runs++;
            if (enc.first != ref.first || enc.second != ref.second || dec.first != pt || dec.second != ref.second) {
                if (bad++ < 5)
                    std::printf("mismatch: len %zu key %zu iv %zu aad %zu pieces %d in place %d\n", len, key_len,
                                iv.size(), aad.size(), pieces, in_place);
            }
        }
    }
    std::printf("crypto: %d GCM runs against the reference, %d differ\n", runs, bad);
    CHECK(bad == 0);
}

}  // namespace

int main(int argc, char** argv)
{
    const bool timed = argc > 1 && std::strcmp(argv[1], "rate") == 0;
    if (!timed) {
        test_against_reference();
        CHECK(mbedtls_gcm_self_test(0) == 0);
    }
    const bool cpu = cpu_has_aes();
    const bool used = mbedtls_accelerated();
    const double rate = gcm_rate(timed ? 256 : 16);
    std::printf("crypto: CPU AES %s, mbedTLS accelerated %s, AES-256-GCM %.0f MB/s\n", cpu ? "yes" : "no",
                used ? "yes" : "no", rate);
    if (cpu) {
        CHECK(used);
        // with the instructions over 1 GB/s; mbedTLS's own AES-NI code
        // block by block 160-250 MB/s, its table code about 100 MB/s
        CHECK(!timed || rate > 500);
    }
    return test::result();
}
