// SPDX-License-Identifier: GPL-3.0-or-later
// The server's side of CredSSP with NTLMv2, for tests: it sends a CHALLENGE
// (with a timestamp, so the client adds a MIC), checks the client's NTLMv2
// proof, MIC and public key binding, proves the key back and reads the
// credentials. Built from the NTLM pieces the client uses; the fixed vectors
// in test_ntlm keep those pieces honest.
#pragma once

#include <cstring>
#include <memory>
#include <optional>
#include <string>

#include "proto/credssp.h"
#include "proto/ntlm.h"

namespace fake {

using namespace urdpc;

struct CredSspServer
{
    std::string user = "User";
    std::string domain;
    std::string password = "Password";
    Bytes public_key = Bytes{0x30, 0x82, 0x01, 0x0a, 0x02, 0x82, 0x01, 0x01, 0x00, 0xc0, 0xff, 0xee};
    uint32_t version = 6;

    Bytes negotiate;
    Bytes challenge;
    std::unique_ptr<NtlmSealer> rx;
    std::unique_ptr<NtlmSealer> tx;
    std::optional<Bytes> credentials;  // TSCredentials, once read

    static ByteView field(ByteView msg, size_t at)
    {
        Reader r(msg.subspan(at));
        const uint16_t len = r.u16le();
        r.u16le();
        const uint32_t off = r.u32le();
        if (!r.ok() || off + len > msg.size())
            return {};
        return msg.subspan(off, len);
    }

    // NEGOTIATE in, CHALLENGE out
    std::optional<Bytes> on_negotiate(ByteView ts)
    {
        const auto r = parse_ts_request(ts);
        if (!r || !r->nego_token)
            return std::nullopt;
        negotiate = *r->nego_token;
        const uint8_t av[] = {0x01, 0x00, 0x04, 0x00, 'S', 0, 'V', 0,                      // NbComputerName
                              0x07, 0x00, 0x08, 0x00, 1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 0};  // timestamp, EOL
        Writer w;
        w.bytes("NTLMSSP", 8);
        w.u32le(2);
        w.u16le(0);
        w.u16le(0);
        w.u32le(56);
        w.u32le(kNtlmUnicode | kNtlmSign | kNtlmSeal | kNtlmNtlm | kNtlmAlwaysSign | kNtlmExtendedSessionSecurity |
                kNtlmTargetInfo | kNtlmVersion | kNtlm128 | kNtlmKeyExchange | kNtlm56);
        const uint8_t sc[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
        w.bytes(sc, 8);
        w.zeros(8);
        w.u16le(sizeof av);
        w.u16le(sizeof av);
        w.u32le(56);
        w.zeros(8);
        w.bytes(av, sizeof av);
        challenge = w.take();
        TsRequest out;
        out.version = version;
        out.nego_token = challenge;
        return encode_ts_request(out);
    }

    // AUTHENTICATE + pubKeyAuth in; the server's pubKeyAuth out, or a
    // TSRequest with an error code when the proof does not check
    Bytes on_authenticate(ByteView ts, bool* accepted)
    {
        *accepted = false;
        TsRequest out;
        out.version = version;
        out.error_code = 0xC000006D;
        const auto r = parse_ts_request(ts);
        if (!r || !r->nego_token || !r->pub_key_auth)
            return encode_ts_request(out);
        const Bytes& auth = *r->nego_token;
        const ByteView nt = field(auth, 20);
        const ByteView ek = field(auth, 52);
        if (nt.size() <= 16 || ek.size() != 16 || auth.size() < 88)
            return encode_ts_request(out);
        const Digest16 ntowf = ntowf_v2(password, user, domain);
        Bytes sc = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
        sc.insert(sc.end(), nt.begin() + 16, nt.end());
        const Digest16 proof = hmac_md5(ByteView(ntowf.data(), 16), sc);
        if (std::memcmp(proof.data(), nt.data(), 16) != 0)
            return encode_ts_request(out);
        const Digest16 base = hmac_md5(ByteView(ntowf.data(), 16), ByteView(proof.data(), 16));
        Rc4 kx(ByteView(base.data(), 16));
        const Bytes key = kx.apply(ek);
        Digest16 exported{};
        std::memcpy(exported.data(), key.data(), 16);
        Bytes zeroed = auth;
        std::memset(zeroed.data() + 72, 0, 16);
        Bytes all = negotiate;
        all.insert(all.end(), challenge.begin(), challenge.end());
        all.insert(all.end(), zeroed.begin(), zeroed.end());
        const Digest16 mic = hmac_md5(ByteView(exported.data(), 16), all);
        if (std::memcmp(mic.data(), auth.data() + 72, 16) != 0)
            return encode_ts_request(out);
        rx = std::make_unique<NtlmSealer>(exported, true);
        tx = std::make_unique<NtlmSealer>(exported, false);
        const auto bound = rx->unseal(*r->pub_key_auth);
        if (!bound || !r->client_nonce || *bound != hash("CredSSP Client-To-Server Binding Hash", *r->client_nonce))
            return encode_ts_request(out);
        out.error_code.reset();
        out.pub_key_auth = tx->seal(hash("CredSSP Server-To-Client Binding Hash", *r->client_nonce));
        *accepted = true;
        return encode_ts_request(out);
    }

    bool on_credentials(ByteView ts)
    {
        const auto r = parse_ts_request(ts);
        if (!r || !r->auth_info || !rx)
            return false;
        credentials = rx->unseal(*r->auth_info);
        return credentials.has_value();
    }

    Bytes hash(const char* magic, const Bytes& nonce) const
    {
        Bytes in(reinterpret_cast<const uint8_t*>(magic), reinterpret_cast<const uint8_t*>(magic) + std::strlen(magic) + 1);
        in.insert(in.end(), nonce.begin(), nonce.end());
        in.insert(in.end(), public_key.begin(), public_key.end());
        const auto h = sha256(in);
        return Bytes(h.begin(), h.end());
    }
};

}  // namespace fake
