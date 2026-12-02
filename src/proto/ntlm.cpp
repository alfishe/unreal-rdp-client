// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/ntlm.h"

#include <chrono>
#include <cstring>

namespace urdpc {

namespace {

const uint8_t kSignature[8] = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0};
// the version this client says it is: Windows 10 (10.0.19041), NTLM revision 15
const uint8_t kVersion[8] = {10, 0, 0x61, 0x4A, 0, 0, 0, 15};

// [MS-NLMP] 3.1.1.1: what we offer; the server's CHALLENGE keeps a subset
constexpr uint32_t kOffer = kNtlmUnicode | kNtlmRequestTarget | kNtlmSign | kNtlmSeal | kNtlmNtlm | kNtlmAlwaysSign |
                            kNtlmExtendedSessionSecurity | kNtlmVersion | kNtlm128 | kNtlmKeyExchange | kNtlm56;

Bytes concat(std::initializer_list<ByteView> parts)
{
    Bytes out;
    for (ByteView p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

ByteView view(const Digest16& d) { return ByteView(d.data(), d.size()); }

Digest16 derive(const Digest16& key, const char* magic)
{
    // the magic constants include their terminating NUL
    const ByteView m(reinterpret_cast<const uint8_t*>(magic), std::strlen(magic) + 1);
    return md5(concat({view(key), m}));
}

// the current time as a FILETIME (100 ns since 1601)
uint64_t filetime_now()
{
    const auto unix100ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count() /
        100;
    return static_cast<uint64_t>(unix100ns) + 116444736000000000ull;
}

void field(Writer& w, size_t len, size_t offset)
{
    w.u16le(static_cast<uint16_t>(len));
    w.u16le(static_cast<uint16_t>(len));
    w.u32le(static_cast<uint32_t>(offset));
}

}  // namespace

Bytes utf16le(const std::string& s)
{
    Bytes out;
    for (char16_t c : utf8_to_utf16(s)) {
        out.push_back(static_cast<uint8_t>(c));
        out.push_back(static_cast<uint8_t>(c >> 8));
    }
    return out;
}

std::string ntlm_upper(const std::string& s)
{
    std::u16string u = utf8_to_utf16(s);
    for (char16_t& c : u) {
        if ((c >= u'a' && c <= u'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= 0x430 && c <= 0x44F))
            c = static_cast<char16_t>(c - 0x20);
        else if (c >= 0x450 && c <= 0x45F)
            c = static_cast<char16_t>(c - 0x50);
    }
    std::string out;
    for (size_t i = 0; i < u.size(); ++i) {
        uint32_t cp = u[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < u.size())
            cp = 0x10000 + ((cp - 0xD800) << 10) + (u[++i] - 0xDC00);
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    return out;
}

Digest16 ntowf_v2(const std::string& password, const std::string& user, const std::string& domain)
{
    Bytes pw = utf16le(password);
    Digest16 nt = md4(pw);
    wipe(pw.data(), pw.size());
    const Bytes who = utf16le(ntlm_upper(user) + domain);
    Digest16 out = hmac_md5(view(nt), who);
    wipe(nt.data(), nt.size());
    return out;
}

NtlmV2Response ntlm_v2_response(const Digest16& ntowf, ByteView server_challenge, ByteView client_challenge,
                                uint64_t time, ByteView av_pairs)
{
    Writer temp;
    temp.u8(1);
    temp.u8(1);
    temp.zeros(6);
    temp.u32le(static_cast<uint32_t>(time));
    temp.u32le(static_cast<uint32_t>(time >> 32));
    temp.bytes(client_challenge);
    temp.zeros(4);
    temp.bytes(av_pairs);
    temp.zeros(4);
    const Digest16 proof = hmac_md5(view(ntowf), concat({server_challenge, ByteView(temp.data())}));
    NtlmV2Response r;
    r.nt_response = concat({view(proof), ByteView(temp.data())});
    r.session_base_key = hmac_md5(view(ntowf), view(proof));
    return r;
}

Digest16 channel_binding_hash(ByteView cert_hash)
{
    static const char kPrefix[] = "tls-server-end-point:";
    Writer w;
    w.zeros(16);  // initiator and acceptor: address types and lengths 0
    w.u32le(static_cast<uint32_t>(sizeof kPrefix - 1 + cert_hash.size()));
    w.bytes(kPrefix, sizeof kPrefix - 1);
    w.bytes(cert_hash);
    return md5(w.data());
}

NtlmSealer::NtlmSealer(const Digest16& exported_key, bool client_to_server)
    : sign_(derive(exported_key, client_to_server ? "session key to client-to-server signing key magic constant"
                                                  : "session key to server-to-client signing key magic constant")),
      seal_key_(derive(exported_key, client_to_server ? "session key to client-to-server sealing key magic constant"
                                                      : "session key to server-to-client sealing key magic constant")),
      rc4_(view(seal_key_))
{
}

Bytes NtlmSealer::seal(ByteView msg)
{
    Writer seq;
    seq.u32le(seq_);
    const Digest16 mac = hmac_md5(view(sign_), concat({ByteView(seq.data()), msg}));
    Bytes enc(msg.begin(), msg.end());
    rc4_.apply(enc.data(), enc.size());
    uint8_t checksum[8];
    std::memcpy(checksum, mac.data(), 8);
    rc4_.apply(checksum, 8);  // key exchange: the checksum sealed too, after the message
    Writer out;
    out.u32le(1);
    out.bytes(checksum, 8);
    out.u32le(seq_);
    out.bytes(enc);
    ++seq_;
    return out.take();
}

std::optional<Bytes> NtlmSealer::unseal(ByteView token)
{
    if (token.size() < 16)
        return std::nullopt;
    Reader r(token);
    const uint32_t version = r.u32le();
    const ByteView sealed_checksum = r.bytes(8);
    const uint32_t seq = r.u32le();
    Bytes msg(token.begin() + 16, token.end());
    rc4_.apply(msg.data(), msg.size());
    uint8_t checksum[8];
    std::memcpy(checksum, sealed_checksum.data(), 8);
    rc4_.apply(checksum, 8);
    Writer s;
    s.u32le(seq_);
    const Digest16 mac = hmac_md5(view(sign_), concat({ByteView(s.data()), ByteView(msg)}));
    const bool ok = version == 1 && seq == seq_ && std::memcmp(mac.data(), checksum, 8) == 0;
    ++seq_;
    if (!ok)
        return std::nullopt;
    return msg;
}

NtlmClient::NtlmClient(Identity id, RandomFn random) : id_(std::move(id)), random_(std::move(random)) {}

NtlmClient::~NtlmClient() { wipe(id_.password.data(), id_.password.size()); }

Bytes NtlmClient::negotiate()
{
    Writer w;
    w.bytes(kSignature, 8);
    w.u32le(1);
    w.u32le(kOffer);
    field(w, 0, 0);  // domain: none (OEM_DOMAIN_SUPPLIED off)
    field(w, 0, 0);  // workstation: none
    w.bytes(kVersion, 8);
    negotiate_msg_ = w.take();
    return negotiate_msg_;
}

std::optional<Bytes> NtlmClient::authenticate(ByteView challenge, std::string* err)
{
    Reader r(challenge);
    const ByteView sig = r.bytes(8);
    const uint32_t type = r.u32le();
    r.skip(8);  // target name
    const uint32_t flags = r.u32le();
    const ByteView server_challenge = r.bytes(8);
    r.skip(8);
    const uint16_t ti_len = r.u16le();
    r.skip(2);
    const uint32_t ti_off = r.u32le();
    if (!r.ok() || std::memcmp(sig.data(), kSignature, 8) != 0 || type != 2) {
        *err = "malformed NTLM challenge";
        return std::nullopt;
    }
    if (static_cast<size_t>(ti_off) + ti_len > challenge.size() || ti_len == 0) {
        *err = "NTLM challenge without target information";
        return std::nullopt;
    }
    if (!(flags & kNtlmExtendedSessionSecurity) || !(flags & kNtlm128) || !(flags & kNtlmSeal)) {
        *err = "NTLM server without extended session security, 128-bit keys or sealing";
        return std::nullopt;
    }
    flags_ = flags & kOffer;
    flags_ |= kNtlmUnicode;

    // the server's AV pairs, with ours added: flags (MIC), channel bindings,
    // target name; its timestamp, when it sent one, is the response's time
    Writer av;
    uint64_t time = time_ ? time_ : filetime_now();
    bool have_time = false;
    Reader ti(challenge.subspan(ti_off, ti_len));
    for (;;) {
        const uint16_t id = ti.u16le();
        const uint16_t len = ti.u16le();
        const ByteView v = ti.bytes(len);
        if (!ti.ok()) {
            *err = "malformed NTLM target information";
            return std::nullopt;
        }
        if (id == kAvEol)
            break;
        if (id == kAvFlags || id == kAvChannelBindings || id == kAvTargetName)
            continue;  // ours below
        if (id == kAvTimestamp && len == 8) {
            Reader t(v);
            time = t.u32le();
            time |= static_cast<uint64_t>(t.u32le()) << 32;
            have_time = true;
        }
        av.u16le(id);
        av.u16le(len);
        av.bytes(v);
    }
    av.u16le(kAvFlags);
    av.u16le(4);
    av.u32le(have_time ? 2 : 0);  // MIC present (only with a timestamp, [MS-NLMP] 3.1.5.1.2)
    if (!cert_hash_.empty()) {
        const Digest16 cb = channel_binding_hash(cert_hash_);
        av.u16le(kAvChannelBindings);
        av.u16le(16);
        av.bytes(view(cb));
    }
    if (!spn_.empty()) {
        const Bytes t = utf16le(spn_);
        av.u16le(kAvTargetName);
        av.u16le(static_cast<uint16_t>(t.size()));
        av.bytes(t);
    }
    av.u16le(kAvEol);
    av.u16le(0);

    uint8_t client_challenge[8];
    random_(client_challenge, 8);
    Digest16 ntowf = ntowf_v2(id_.password, id_.user, id_.domain);
    NtlmV2Response resp = ntlm_v2_response(ntowf, server_challenge, ByteView(client_challenge, 8), time, av.data());
    wipe(ntowf.data(), ntowf.size());

    Digest16 exported = resp.session_base_key;
    Bytes encrypted_key;
    if (flags_ & kNtlmKeyExchange) {
        random_(exported.data(), exported.size());
        Rc4 rc4(view(resp.session_base_key));
        encrypted_key = rc4.apply(view(exported));
    }
    // with a timestamp the LMv2 response is 24 zero bytes ([MS-NLMP] 3.3.2)
    Bytes lm(24, 0);
    if (!have_time) {  // LMv2: HMAC-MD5(NTOWFv2, server + client challenge) + client challenge
        Digest16 nt2 = ntowf_v2(id_.password, id_.user, id_.domain);
        Bytes lmdata = concat({server_challenge, ByteView(client_challenge, 8)});
        const Digest16 p = hmac_md5(view(nt2), lmdata);
        wipe(nt2.data(), nt2.size());
        lm = concat({view(p), ByteView(client_challenge, 8)});
    }
    const Bytes dom = utf16le(id_.domain);
    const Bytes user = utf16le(id_.user);
    const Bytes ws;  // no workstation name

    constexpr size_t kHeader = 88;
    size_t off = kHeader;
    Writer w;
    w.bytes(kSignature, 8);
    w.u32le(3);
    field(w, lm.size(), off);
    off += lm.size();
    field(w, resp.nt_response.size(), off);
    off += resp.nt_response.size();
    field(w, dom.size(), off);
    off += dom.size();
    field(w, user.size(), off);
    off += user.size();
    field(w, ws.size(), off);
    off += ws.size();
    field(w, encrypted_key.size(), off);
    w.u32le(flags_);
    w.bytes(kVersion, 8);
    const size_t mic_at = w.size();
    w.zeros(16);
    w.bytes(lm);
    w.bytes(resp.nt_response);
    w.bytes(dom);
    w.bytes(user);
    w.bytes(ws);
    w.bytes(encrypted_key);
    Bytes msg = w.take();
    if (have_time) {
        const Digest16 mic = hmac_md5(view(exported), concat({ByteView(negotiate_msg_), challenge, ByteView(msg)}));
        std::memcpy(msg.data() + mic_at, mic.data(), 16);
    }
    client_ = std::make_unique<NtlmSealer>(exported, true);
    server_ = std::make_unique<NtlmSealer>(exported, false);
    wipe(exported.data(), exported.size());
    wipe(resp.session_base_key.data(), resp.session_base_key.size());
    return msg;
}

}  // namespace urdpc
