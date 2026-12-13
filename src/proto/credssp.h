// SPDX-License-Identifier: GPL-3.0-or-later
// CredSSP client ([MS-CSSP]) over the TLS connection, with NTLMv2: network
// level authentication (PROTOCOL_HYBRID / HYBRID_EX). Without I/O: the
// driver feeds whole TSRequests (message_length() finds their end) and
// sends what comes out.
//
//   client: TSRequest{negoTokens: NEGOTIATE}
//   server: TSRequest{negoTokens: CHALLENGE}
//   client: TSRequest{negoTokens: AUTHENTICATE, pubKeyAuth, clientNonce}
//   server: TSRequest{pubKeyAuth}     (proves it holds the TLS key)
//   client: TSRequest{authInfo: TSCredentials}   (sealed user/password)
//
// Versions 5 and 6 bind the public key with the client nonce (SHA-256,
// CVE-2018-0886); 2..4 seal the key itself, the server answering with its
// first byte plus one.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "proto/buffer.h"
#include "proto/ntlm.h"

namespace urdpc {

struct TsRequest
{
    uint32_t version = 0;
    std::optional<Bytes> nego_token;  // the first of negoTokens
    std::optional<Bytes> auth_info;
    std::optional<Bytes> pub_key_auth;
    std::optional<uint32_t> error_code;  // NTSTATUS / HRESULT (version 3+)
    std::optional<Bytes> client_nonce;
};
Bytes encode_ts_request(const TsRequest& r);
std::optional<TsRequest> parse_ts_request(ByteView der);
// TSCredentials{credType 1, TSPasswordCreds{domain, user, password}} (UTF-16LE)
Bytes encode_ts_password_credentials(const std::string& domain, const std::string& user,
                                     const std::string& password);

// cryptographic random bytes (PSA)
void system_random(uint8_t* p, size_t n);

// A short text for an error code a server sends (or the code in hex).
std::string credssp_error_text(uint32_t code);
// Whether a code says the user name or password is wrong (another login may
// get in), not that the account or the server keeps this user out.
bool credssp_wrong_credentials(uint32_t code);

class CredSspClient
{
public:
    static constexpr uint32_t kVersion = 6;

    // server_public_key: the SubjectPublicKey of the server's certificate;
    // cert_hash: its SHA-256 (channel bindings); host: for TERMSRV/host
    CredSspClient(NtlmClient::Identity id, Bytes server_public_key, Bytes cert_hash, const std::string& host,
                  RandomFn random);

    // The whole length of the DER element at the start of `avail` once its
    // header is there (the caller waits until that many bytes are in), 0
    // while the header is incomplete, nullopt when it cannot be a TSRequest.
    static std::optional<size_t> message_length(ByteView avail);

    Bytes start();
    enum class Step { More, Done, Failed };
    // one whole TSRequest from the server; what to send goes to *out
    Step receive(ByteView message, Bytes* out, std::string* err);
    // the error code the server refused with (0: none)
    uint32_t server_error() const { return server_error_; }

    // for tests
    void set_ntlm_time(uint64_t t) { ntlm_.set_time(t); }

private:
    enum class State { Start, SentNegotiate, SentAuthenticate, Done, Failed };
    Bytes client_binding() const;
    bool server_binding_ok(ByteView got) const;

    NtlmClient ntlm_;
    NtlmClient::Identity id_;
    Bytes public_key_;
    RandomFn random_;
    State state_ = State::Start;
    uint32_t peer_version_ = kVersion;
    uint32_t server_error_ = 0;
    Bytes nonce_;
};

}  // namespace urdpc
