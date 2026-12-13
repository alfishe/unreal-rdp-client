// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/credssp.h"

#include <psa/crypto.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace urdpc {

namespace {

// ---- DER, the subset TSRequest uses ----

void der_length(Bytes& out, size_t n)
{
    if (n < 0x80) {
        out.push_back(static_cast<uint8_t>(n));
        return;
    }
    uint8_t tmp[8];
    int k = 0;
    while (n) {
        tmp[k++] = static_cast<uint8_t>(n);
        n >>= 8;
    }
    out.push_back(static_cast<uint8_t>(0x80 | k));
    while (k)
        out.push_back(tmp[--k]);
}

Bytes tlv(uint8_t tag, ByteView content)
{
    Bytes out;
    out.push_back(tag);
    der_length(out, content.size());
    out.insert(out.end(), content.begin(), content.end());
    return out;
}

Bytes der_integer(uint32_t v)
{
    // two's complement, minimal: a positive value with the top bit set gets
    // a leading zero; an NTSTATUS (0xC...) is a negative INTEGER as Windows sends it
    const int32_t s = static_cast<int32_t>(v);
    uint8_t b[4] = {static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16), static_cast<uint8_t>(v >> 8),
                    static_cast<uint8_t>(v)};
    int start = 0;
    while (start < 3 && ((s >= 0 && b[start] == 0 && !(b[start + 1] & 0x80)) ||
                         (s < 0 && b[start] == 0xFF && (b[start + 1] & 0x80))))
        ++start;
    return tlv(0x02, ByteView(b + start, 4 - start));
}

Bytes octets(ByteView v) { return tlv(0x04, v); }
Bytes ctx(int n, ByteView v) { return tlv(static_cast<uint8_t>(0xA0 + n), v); }
Bytes seq(ByteView v) { return tlv(0x30, v); }

void append(Bytes& a, const Bytes& b) { a.insert(a.end(), b.begin(), b.end()); }

struct Tlv
{
    uint8_t tag = 0;
    ByteView value;
};

// one TLV from r; definite lengths up to 4 bytes
std::optional<Tlv> read_tlv(Reader& r)
{
    Tlv t;
    t.tag = r.u8();
    uint8_t l = r.u8();
    size_t len = l;
    if (l & 0x80) {
        const int k = l & 0x7F;
        if (k == 0 || k > 4)
            return std::nullopt;
        len = 0;
        for (int i = 0; i < k; ++i)
            len = len << 8 | r.u8();
    }
    t.value = r.bytes(len);
    if (!r.ok())
        return std::nullopt;
    return t;
}

std::optional<uint32_t> int_value(ByteView v)
{
    if (v.empty() || v.size() > 5)
        return std::nullopt;
    // two's complement: a negative INTEGER (an NTSTATUS) keeps its 32 bits
    uint64_t u = (v[0] & 0x80) ? ~0ull : 0;
    for (uint8_t b : v)
        u = (u << 8) | b;
    return static_cast<uint32_t>(u);
}

// [n] { INTEGER } / [n] { OCTET STRING }
std::optional<uint32_t> ctx_int(ByteView v)
{
    Reader r(v);
    auto t = read_tlv(r);
    if (!t || t->tag != 0x02)
        return std::nullopt;
    return int_value(t->value);
}

std::optional<Bytes> ctx_octets(ByteView v)
{
    Reader r(v);
    auto t = read_tlv(r);
    if (!t || t->tag != 0x04)
        return std::nullopt;
    return Bytes(t->value.begin(), t->value.end());
}

const char kClientMagic[] = "CredSSP Client-To-Server Binding Hash";
const char kServerMagic[] = "CredSSP Server-To-Client Binding Hash";

Bytes binding_hash(const char* magic, ByteView nonce, ByteView key)
{
    Bytes in(reinterpret_cast<const uint8_t*>(magic), reinterpret_cast<const uint8_t*>(magic) + std::strlen(magic) + 1);
    in.insert(in.end(), nonce.begin(), nonce.end());
    in.insert(in.end(), key.begin(), key.end());
    const auto h = sha256(in);
    return Bytes(h.begin(), h.end());
}

}  // namespace

Bytes encode_ts_request(const TsRequest& r)
{
    Bytes body = ctx(0, der_integer(r.version));
    if (r.nego_token)
        append(body, ctx(1, seq(seq(ctx(0, octets(*r.nego_token))))));
    if (r.auth_info)
        append(body, ctx(2, octets(*r.auth_info)));
    if (r.pub_key_auth)
        append(body, ctx(3, octets(*r.pub_key_auth)));
    if (r.error_code)
        append(body, ctx(4, der_integer(*r.error_code)));
    if (r.client_nonce)
        append(body, ctx(5, octets(*r.client_nonce)));
    return seq(body);
}

std::optional<TsRequest> parse_ts_request(ByteView der)
{
    Reader top(der);
    auto outer = read_tlv(top);
    if (!outer || outer->tag != 0x30 || !top.empty())  // exactly one message
        return std::nullopt;
    TsRequest req;
    bool have_version = false;
    Reader r(outer->value);
    while (!r.empty()) {
        auto f = read_tlv(r);
        if (!f)
            return std::nullopt;
        switch (f->tag) {
        case 0xA0: {
            auto v = ctx_int(f->value);
            if (!v)
                return std::nullopt;
            req.version = *v;
            have_version = true;
            break;
        }
        case 0xA1: {  // NegoData: SEQUENCE OF SEQUENCE { [0] OCTET STRING }
            Reader n(f->value);
            auto list = read_tlv(n);
            if (!list || list->tag != 0x30)
                return std::nullopt;
            Reader items(list->value);
            if (!items.empty()) {
                auto item = read_tlv(items);
                if (!item || item->tag != 0x30)
                    return std::nullopt;
                Reader in(item->value);
                auto tok = read_tlv(in);
                if (!tok || tok->tag != 0xA0)
                    return std::nullopt;
                req.nego_token = ctx_octets(tok->value);
                if (!req.nego_token)
                    return std::nullopt;
            }
            break;
        }
        case 0xA2:
            if (!(req.auth_info = ctx_octets(f->value)))
                return std::nullopt;
            break;
        case 0xA3:
            if (!(req.pub_key_auth = ctx_octets(f->value)))
                return std::nullopt;
            break;
        case 0xA4:
            if (!(req.error_code = ctx_int(f->value)))
                return std::nullopt;
            break;
        case 0xA5:
            if (!(req.client_nonce = ctx_octets(f->value)))
                return std::nullopt;
            break;
        default:
            break;  // a field of a later version
        }
    }
    if (!have_version)
        return std::nullopt;
    return req;
}

Bytes encode_ts_password_credentials(const std::string& domain, const std::string& user, const std::string& password)
{
    Bytes pw = utf16le(password);
    Bytes creds = ctx(0, octets(utf16le(domain)));
    append(creds, ctx(1, octets(utf16le(user))));
    append(creds, ctx(2, octets(pw)));
    wipe(pw.data(), pw.size());
    Bytes inner = seq(creds);
    wipe(creds.data(), creds.size());
    Bytes body = ctx(0, der_integer(1));
    append(body, ctx(1, octets(inner)));
    wipe(inner.data(), inner.size());
    return seq(body);
}

void system_random(uint8_t* p, size_t n)
{
    // psa_crypto_init() is idempotent; without randomness nothing here is safe
    if (psa_crypto_init() != PSA_SUCCESS || psa_generate_random(p, n) != PSA_SUCCESS)
        std::abort();
}

std::string credssp_error_text(uint32_t code)
{
    switch (code) {
    case 0xC000006D: return "logon failure: wrong user name or password";
    case 0xC000006E: return "account restriction";
    case 0xC0000070: return "logon not allowed from this workstation";
    case 0xC0000071: return "password expired";
    case 0xC0000072: return "account disabled";
    case 0xC0000193: return "account expired";
    case 0xC0000224: return "password must be changed";
    case 0xC0000234: return "account locked out";
    case 0xC0000022: return "access denied";
    case 0x80090302: return "the server does not support the client's authentication (SEC_E_UNSUPPORTED_FUNCTION)";
    case 0x8009030C: return "logon failure (SEC_E_LOGON_DENIED)";
    case 0x80090346: return "channel bindings do not match (SEC_E_BAD_BINDINGS)";
    default: break;
    }
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", code);
    return b;
}

bool credssp_wrong_credentials(uint32_t code)
{
    switch (code) {
    case 0xC000006D:  // STATUS_LOGON_FAILURE
    case 0xC000006A:  // STATUS_WRONG_PASSWORD
    case 0xC0000064:  // STATUS_NO_SUCH_USER
    case 0x8009030C:  // SEC_E_LOGON_DENIED
        return true;
    default:
        return false;
    }
}

CredSspClient::CredSspClient(NtlmClient::Identity id, Bytes server_public_key, Bytes cert_hash,
                             const std::string& host, RandomFn random)
    : ntlm_(id, random), id_(std::move(id)), public_key_(std::move(server_public_key)), random_(std::move(random))
{
    ntlm_.set_target_name("TERMSRV/" + host);
    ntlm_.set_cert_hash(std::move(cert_hash));
}

std::optional<size_t> CredSspClient::message_length(ByteView avail)
{
    if (avail.empty())
        return 0;
    if (avail[0] != 0x30)
        return std::nullopt;
    if (avail.size() < 2)
        return 0;
    const uint8_t l = avail[1];
    if (!(l & 0x80))
        return 2 + static_cast<size_t>(l);
    const int k = l & 0x7F;
    if (k == 0 || k > 4)
        return std::nullopt;
    if (avail.size() < static_cast<size_t>(2 + k))
        return 0;
    size_t len = 0;
    for (int i = 0; i < k; ++i)
        len = len << 8 | avail[2 + i];
    if (len > (1u << 20))
        return std::nullopt;
    return 2 + k + len;
}

Bytes CredSspClient::start()
{
    TsRequest r;
    r.version = kVersion;
    r.nego_token = ntlm_.negotiate();
    state_ = State::SentNegotiate;
    return encode_ts_request(r);
}

Bytes CredSspClient::client_binding() const
{
    if (peer_version_ >= 5)
        return binding_hash(kClientMagic, nonce_, public_key_);
    return public_key_;
}

bool CredSspClient::server_binding_ok(ByteView got) const
{
    if (peer_version_ >= 5) {
        const Bytes want = binding_hash(kServerMagic, nonce_, public_key_);
        return got.size() == want.size() && std::memcmp(got.data(), want.data(), want.size()) == 0;
    }
    Bytes want = public_key_;
    if (want.empty())
        return false;
    want[0] = static_cast<uint8_t>(want[0] + 1);
    return got.size() == want.size() && std::memcmp(got.data(), want.data(), want.size()) == 0;
}

CredSspClient::Step CredSspClient::receive(ByteView message, Bytes* out, std::string* err)
{
    auto fail = [&](std::string why) {
        state_ = State::Failed;
        *err = std::move(why);
        return Step::Failed;
    };
    const auto req = parse_ts_request(message);
    if (!req)
        return fail("malformed CredSSP message");
    if (req->error_code && *req->error_code != 0) {
        server_error_ = *req->error_code;
        return fail("NLA: the server refused: " + credssp_error_text(*req->error_code));
    }
    switch (state_) {
    case State::SentNegotiate: {
        if (!req->nego_token)
            return fail("NLA: no NTLM challenge from the server");
        peer_version_ = std::min(req->version, kVersion);
        const auto auth = ntlm_.authenticate(*req->nego_token, err);
        if (!auth)
            return fail("NLA: " + *err);
        TsRequest r;
        r.version = kVersion;
        r.nego_token = *auth;
        if (peer_version_ >= 5) {
            nonce_.resize(32);
            random_(nonce_.data(), nonce_.size());
            r.client_nonce = nonce_;
        }
        r.pub_key_auth = ntlm_.client_sealer()->seal(client_binding());
        *out = encode_ts_request(r);
        state_ = State::SentAuthenticate;
        return Step::More;
    }
    case State::SentAuthenticate: {
        if (!req->pub_key_auth)
            return fail("NLA: the server did not prove its key");
        const auto key = ntlm_.server_sealer()->unseal(*req->pub_key_auth);
        if (!key)
            return fail("NLA: the server's answer does not decrypt (wrong password?)");
        if (!server_binding_ok(*key))
            return fail("NLA: the server's public key does not match the TLS certificate");
        Bytes creds = encode_ts_password_credentials(id_.domain, id_.user, id_.password);
        TsRequest r;
        r.version = kVersion;
        r.auth_info = ntlm_.client_sealer()->seal(creds);
        wipe(creds.data(), creds.size());
        *out = encode_ts_request(r);
        wipe(id_.password.data(), id_.password.size());
        state_ = State::Done;
        return Step::Done;
    }
    default:
        return fail("NLA: unexpected CredSSP message");
    }
}

}  // namespace urdpc
