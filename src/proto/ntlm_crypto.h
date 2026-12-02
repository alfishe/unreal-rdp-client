// SPDX-License-Identifier: GPL-3.0-or-later
// The hashes and the cipher NTLM is built on ([MS-NLMP] 3.4, 6). MD4 and RC4
// are here because mbedTLS 3 dropped them; MD5, HMAC-MD5 and SHA-256 come
// from mbedTLS.
#pragma once

#include <array>
#include <cstdint>

#include "proto/buffer.h"

namespace urdpc {

using Digest16 = std::array<uint8_t, 16>;

Digest16 md4(ByteView data);  // RFC 1320
Digest16 md5(ByteView data);
Digest16 hmac_md5(ByteView key, ByteView data);
std::array<uint8_t, 32> sha256(ByteView data);

// RC4 as a stream: every call continues the key stream (NTLM seals the
// message, then the checksum, with one handle).
class Rc4
{
public:
    explicit Rc4(ByteView key);
    void apply(uint8_t* p, size_t n);
    Bytes apply(ByteView in)
    {
        Bytes out(in.begin(), in.end());
        apply(out.data(), out.size());
        return out;
    }

private:
    std::array<uint8_t, 256> s_{};
    uint8_t i_ = 0;
    uint8_t j_ = 0;
};

// Wipes a buffer that held a secret (the compiler may not drop it).
void wipe(void* p, size_t n);

}  // namespace urdpc
