// SPDX-License-Identifier: GPL-3.0-or-later
// AES-GCM's bulk path (3rdparty/mbedtls/library/gcm_x86_bulk.c) is taken for
// all it can take, for every key size and both ways. Losing it changes no
// result, only the speed, four times and more: this counts instead of timing,
// the same on any machine. CMakeLists.txt compiles gcm.c for this test with
// its call to the bulk path renamed to the counter here.
#include <cstdio>
#include <vector>

#include "check.h"
#include "mbedtls/gcm.h"

extern "C" {
#include "gcm_x86_bulk.h"
}

#if defined(URDPC_GCM_X86_BULK)

#include "aesni.h"

namespace {
size_t done_in_bulk = 0;
}

extern "C" size_t counted_gcm_x86_bulk(const unsigned char* rk, int nr, const unsigned char h[16], unsigned char y[16],
                                       unsigned char ghash[16], int decrypt, const unsigned char* in,
                                       unsigned char* out, size_t len)
{
    const size_t n = urdpc_gcm_x86_bulk(rk, nr, h, y, ghash, decrypt, in, out, len);
    done_in_bulk += n;
    return n;
}

int main()
{
    if (!urdpc_gcm_x86_bulk_supported()) {
        std::printf("this CPU has no AES instructions: skipped\n");
        return test::result();
    }
    CHECK(mbedtls_aesni_has_support(MBEDTLS_AESNI_AES) && mbedtls_aesni_has_support(MBEDTLS_AESNI_CLMUL));
    const unsigned char key[32] = {1, 2, 3}, iv[12] = {4, 5, 6};
    for (const unsigned bits : {128u, 192u, 256u}) {
        for (const size_t len : {size_t{127}, size_t{128}, size_t{1000}, size_t{16384}}) {
            const std::vector<unsigned char> in(len, 0x5a);
            std::vector<unsigned char> out(len), back(len);
            unsigned char tag[16];
            mbedtls_gcm_context g;
            mbedtls_gcm_init(&g);
            CHECK(mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key, bits) == 0);
            done_in_bulk = 0;
            CHECK(mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, len, iv, sizeof iv, nullptr, 0, in.data(),
                                            out.data(), sizeof tag, tag) == 0);
            CHECK_EQ(done_in_bulk, len / 128 * 128);
            done_in_bulk = 0;
            CHECK(mbedtls_gcm_auth_decrypt(&g, len, iv, sizeof iv, nullptr, 0, tag, sizeof tag, out.data(),
                                           back.data()) == 0);
            CHECK_EQ(done_in_bulk, len / 128 * 128);
            CHECK(back == in);
            mbedtls_gcm_free(&g);
        }
    }
    return test::result();
}

#else

int main()
{
    std::printf("no bulk path for this CPU: skipped\n");
    return test::result();
}

#endif
