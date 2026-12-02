// SPDX-License-Identifier: GPL-3.0-or-later
// NTLMv2 client ([MS-NLMP]) for CredSSP: the three messages with extended
// session security, key exchange, MIC and channel bindings, and the
// signing/sealing of the messages that follow (CredSSP's public key and
// credentials). Connection-oriented: one sequence number per direction.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "proto/buffer.h"
#include "proto/ntlm_crypto.h"

namespace urdpc {

// [MS-NLMP] 2.2.2.5
enum : uint32_t {
    kNtlmUnicode = 0x00000001,
    kNtlmRequestTarget = 0x00000004,
    kNtlmSign = 0x00000010,
    kNtlmSeal = 0x00000020,
    kNtlmNtlm = 0x00000200,
    kNtlmAlwaysSign = 0x00008000,
    kNtlmExtendedSessionSecurity = 0x00080000,
    kNtlmTargetInfo = 0x00800000,
    kNtlmVersion = 0x02000000,
    kNtlm128 = 0x20000000,
    kNtlmKeyExchange = 0x40000000,
    kNtlm56 = 0x80000000,
};

// AV_PAIR ids ([MS-NLMP] 2.2.2.1)
enum : uint16_t {
    kAvEol = 0,
    kAvNbComputerName = 1,
    kAvNbDomainName = 2,
    kAvFlags = 6,
    kAvTimestamp = 7,
    kAvTargetName = 9,
    kAvChannelBindings = 10,
};

using RandomFn = std::function<void(uint8_t*, size_t)>;

// UTF-16LE bytes of a UTF-8 string
Bytes utf16le(const std::string& s);
// the uppercase NTLM uses for the user name (ASCII, Latin-1, Cyrillic)
std::string ntlm_upper(const std::string& s);

// NTOWFv2 ([MS-NLMP] 3.3.2)
Digest16 ntowf_v2(const std::string& password, const std::string& user, const std::string& domain);

struct NtlmV2Response
{
    Bytes nt_response;  // NTProofStr + temp
    Digest16 session_base_key{};
};
// [MS-NLMP] 3.3.2: temp = 01 01 00.. time client-challenge 0 av-pairs 0
NtlmV2Response ntlm_v2_response(const Digest16& ntowf, ByteView server_challenge, ByteView client_challenge,
                                uint64_t time, ByteView av_pairs);

// The channel binding hash: MD5 of gss_channel_bindings_struct with
// "tls-server-end-point:" + the hash of the server's certificate (RFC 5929).
Digest16 channel_binding_hash(ByteView cert_hash);

// signing and sealing of one direction ([MS-NLMP] 3.4.4.2, 3.4.5): extended
// session security, 128-bit keys, key exchange
class NtlmSealer
{
public:
    NtlmSealer(const Digest16& exported_key, bool client_to_server);
    // signature (16 bytes) followed by the encrypted message, as
    // EncryptMessage writes them for CredSSP
    Bytes seal(ByteView msg);
    // the reverse; nullopt when the signature does not match
    std::optional<Bytes> unseal(ByteView token);
    const Digest16& signing_key() const { return sign_; }
    const Digest16& sealing_key() const { return seal_key_; }

private:
    Digest16 sign_{};
    Digest16 seal_key_{};
    Rc4 rc4_;
    uint32_t seq_ = 0;
};

class NtlmClient
{
public:
    struct Identity
    {
        std::string user;
        std::string domain;
        std::string password;
    };
    NtlmClient(Identity id, RandomFn random);
    ~NtlmClient();
    // "TERMSRV/host" (MsvAvTargetName)
    void set_target_name(std::string spn) { spn_ = std::move(spn); }
    // SHA-256 of the server's certificate (MsvAvChannelBindings)
    void set_cert_hash(Bytes h) { cert_hash_ = std::move(h); }
    // for tests: the time when the challenge has no timestamp (FILETIME)
    void set_time(uint64_t t) { time_ = t; }

    Bytes negotiate();
    // AUTHENTICATE for the server's CHALLENGE; nullopt (with *err) on a
    // malformed challenge or one without what NTLMv2 needs
    std::optional<Bytes> authenticate(ByteView challenge, std::string* err);

    // after authenticate(): this side's and the server's sealing
    NtlmSealer* client_sealer() { return client_.get(); }
    NtlmSealer* server_sealer() { return server_.get(); }
    uint32_t flags() const { return flags_; }

private:
    Identity id_;
    RandomFn random_;
    std::string spn_;
    Bytes cert_hash_;
    uint64_t time_ = 0;
    Bytes negotiate_msg_;
    uint32_t flags_ = 0;
    std::unique_ptr<NtlmSealer> client_;
    std::unique_ptr<NtlmSealer> server_;
};

}  // namespace urdpc
