// SPDX-License-Identifier: GPL-3.0-or-later
// NTLMv2 and CredSSP pieces against the published vectors:
// - MD4: RFC 1320 appendix A.5; the NT hash of "Password" ([MS-NLMP] 4.2.2.1.2);
// - RC4: the classic vectors (Key/Plaintext, Wiki/pedia, Secret/Attack at dawn);
// - NTLMv2 ([MS-NLMP] 4.2.4): NTOWFv2, the response's NTProofStr, the session
//   base key, the encrypted random session key, the client's signing and
//   sealing keys and the sealed "Plaintext" with its signature;
// - TSRequest DER: round trip, a negative error code (an NTSTATUS), the
//   length a driver needs before the message is complete;
// - a whole CredSSP exchange against a scripted server built from the same
//   NTLM pieces (server side sealing/unsealing, binding hash with the nonce).
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

#include "check.h"
#include "proto/credssp.h"
#include "proto/ntlm.h"

using namespace urdpc;

namespace {

Bytes hex(const char* s)
{
    Bytes out;
    auto v = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    for (; s[0] && s[1]; s += 2) {
        while (*s == ' ')
            ++s;
        out.push_back(static_cast<uint8_t>(v(s[0]) << 4 | v(s[1])));
    }
    return out;
}

template <class T>
bool same(const T& a, const Bytes& b)
{
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), b.size()) == 0;
}

ByteView str(const char* s) { return ByteView(reinterpret_cast<const uint8_t*>(s), std::strlen(s)); }

void md4_vectors()
{
    CHECK(same(md4(str("")), hex("31d6cfe0d16ae931b73c59d7e0c089c0")));
    CHECK(same(md4(str("a")), hex("bde52cb31de33e46245e05fbdbd6fb24")));
    CHECK(same(md4(str("abc")), hex("a448017aaf21d8525fc10ae87aa6729d")));
    CHECK(same(md4(str("message digest")), hex("d9130a8164549fe818874806e1c7014b")));
    CHECK(same(md4(str("12345678901234567890123456789012345678901234567890123456789012345678901234567890")),
               hex("e33b4ddc9c38f2199c3e7b164fcc0536")));
    CHECK(same(md4(utf16le("Password")), hex("a4f49c406510bdcab6824ee7c30fd852")));
}

void rc4_vectors()
{
    Rc4 a(str("Key"));
    CHECK(same(a.apply(str("Plaintext")), hex("bbf316e8d940af0ad3")));
    Rc4 b(str("Wiki"));
    CHECK(same(b.apply(str("pedia")), hex("1021bf0420")));
    Rc4 c(str("Secret"));
    CHECK(same(c.apply(str("Attack at dawn")), hex("45a01f645fc35b383552544b9bf5")));
}

// [MS-NLMP] 4.2.4: User / Domain / Password, server "Server"
void nlmp_v2_vectors()
{
    const Digest16 ntowf = ntowf_v2("Password", "User", "Domain");
    CHECK(same(ntowf, hex("0c868a403bfd7a93a3001ef22ef02e3f")));
    const Bytes server_challenge = hex("0123456789abcdef");
    const Bytes client_challenge = hex("aaaaaaaaaaaaaaaa");
    // the CHALLENGE's target information: NbDomainName "Domain", NbComputerName "Server"
    const Bytes av = hex(
        "02000c0044006f006d00610069006e00"
        "01000c005300650072007600650072000000 0000");
    const NtlmV2Response r = ntlm_v2_response(ntowf, server_challenge, client_challenge, 0, av);
    CHECK(r.nt_response.size() > 16);
    CHECK(same(Bytes(r.nt_response.begin(), r.nt_response.begin() + 16), hex("68cd0ab851e51c96aabc927bebef6a1c")));
    CHECK(same(r.session_base_key, hex("8de40ccadbc14a82f15cb0ad0de95ca3")));
    // key exchange: the random session key 55.. sealed with the session base key
    const Bytes random_key = hex("55555555555555555555555555555555");
    Rc4 kx(ByteView(r.session_base_key.data(), 16));
    CHECK(same(kx.apply(random_key), hex("c5dad2544fc9799094ce1ce90bc9d03e")));
    Digest16 exported{};
    std::memcpy(exported.data(), random_key.data(), 16);
    NtlmSealer client(exported, true);
    CHECK(same(client.signing_key(), hex("4788dc861b4782f35d43fd98fe1a2d39")));
    CHECK(same(client.sealing_key(), hex("59f600973cc4960a25480a7c196e4c58")));
    const Bytes sealed = client.seal(utf16le("Plaintext"));
    CHECK(same(sealed, hex("010000007fb38ec5c55d497600000000"
                           "54e50165bf1936dc996020c1811b0f06fb5f")));
    // the receiving side reads it back; a second message has sequence 1
    NtlmSealer rx(exported, true);
    const auto back = rx.unseal(sealed);
    CHECK(back && *back == utf16le("Plaintext"));
    const Bytes second = client.seal(str("x"));
    CHECK(same(Bytes(second.begin() + 12, second.begin() + 16), hex("01000000")));
    // a token whose header claims another sequence number is refused even
    // when the checksum matches (it covers the receiver's own counter)
    NtlmSealer tx(exported, true), rx3(exported, true);
    Bytes forged = tx.seal(str("abc"));
    forged[12] = 5;
    CHECK(!rx3.unseal(forged).has_value());
}

void ts_request_der()
{
    TsRequest r;
    r.version = 6;
    r.nego_token = Bytes(300, 0x42);  // long form lengths
    r.pub_key_auth = hex("0102");
    r.client_nonce = Bytes(32, 7);
    const Bytes der = encode_ts_request(r);
    const auto p = parse_ts_request(der);
    CHECK(p.has_value());
    if (p) {
        CHECK_EQ(p->version, 6u);
        CHECK(p->nego_token && *p->nego_token == *r.nego_token);
        CHECK(p->pub_key_auth && *p->pub_key_auth == *r.pub_key_auth);
        CHECK(p->client_nonce && *p->client_nonce == *r.client_nonce);
        CHECK(!p->auth_info && !p->error_code);
    }
    // the length is known from the header; a part is "need more"
    CHECK(CredSspClient::message_length(der) == der.size());
    CHECK(CredSspClient::message_length(ByteView(der.data(), 3)) == 0u);
    CHECK(CredSspClient::message_length(ByteView(der.data(), 1)) == 0u);
    CHECK(!CredSspClient::message_length(hex("0300")).has_value());  // a TPKT is no TSRequest
    // a server's refusal: the NTSTATUS as a negative INTEGER
    TsRequest e;
    e.version = 6;
    e.error_code = 0xC000006D;
    const auto pe = parse_ts_request(encode_ts_request(e));
    CHECK(pe && pe->error_code && *pe->error_code == 0xC000006Du);
    CHECK(same(encode_ts_request(e), hex("300da003020106a4060204c000006d")));
    // minimal two's complement: -123 is one byte, 0x80 needs a leading zero
    TsRequest m;
    m.version = 6;
    m.error_code = 0xFFFFFF85;
    CHECK(same(encode_ts_request(m), hex("300aa003020106a403020185")));
    m.error_code = 0x80;
    CHECK(same(encode_ts_request(m), hex("300ba003020106a40402020080")));
    const auto pm = parse_ts_request(hex("300aa003020106a403020185"));
    CHECK(pm && pm->error_code && *pm->error_code == 0xFFFFFF85u);
    // wrong user name or password (the login form asks again) or the account
    // kept out (it does not)
    CHECK(credssp_wrong_credentials(0xC000006D) && credssp_wrong_credentials(0xC000006A));
    CHECK(credssp_wrong_credentials(0xC0000064) && credssp_wrong_credentials(0x8009030C));
    CHECK(!credssp_wrong_credentials(0xC0000234) && !credssp_wrong_credentials(0xC0000072));
    CHECK(!credssp_wrong_credentials(0xC0000022) && !credssp_wrong_credentials(0x80090346));
    CHECK(!credssp_wrong_credentials(0));
    // garbage does not parse
    CHECK(parse_ts_request(hex("3005a003020106")).has_value());   // the version alone is a TSRequest
    CHECK(!parse_ts_request(hex("3005a0030201")).has_value());    // cut short
    CHECK(!parse_ts_request(hex("3105a003020106")).has_value());  // not a SEQUENCE
    CHECK(!parse_ts_request(hex("3005a003040106")).has_value());  // version not an INTEGER
    CHECK(!parse_ts_request(hex("30")).has_value());
    CHECK(!parse_ts_request(hex("3005a00302010600")).has_value());  // bytes after the message
}

// a deterministic "random": a counter
RandomFn counter()
{
    auto n = std::make_shared<uint8_t>(0);
    return [n](uint8_t* p, size_t k) {
        for (size_t i = 0; i < k; ++i)
            p[i] = (*n)++;
    };
}

Bytes challenge_message(const Bytes& av, uint32_t flags)
{
    Writer w;
    w.bytes("NTLMSSP", 8);
    w.u32le(2);
    w.u16le(0);
    w.u16le(0);
    w.u32le(56);
    w.u32le(flags);
    w.bytes(hex("0123456789abcdef"));
    w.zeros(8);
    w.u16le(static_cast<uint16_t>(av.size()));
    w.u16le(static_cast<uint16_t>(av.size()));
    w.u32le(56);
    w.zeros(8);  // version
    w.bytes(av);
    return w.take();
}

// The server's side of the exchange, from the NTLM pieces: it checks the
// client's NTLMv2 response and MIC, the public key binding, and reads the
// credentials back.
void credssp_exchange(bool right_password, uint32_t server_version, bool bad_proof = false)
{
    const Bytes pubkey = hex("3082010a0282010100c0ffee");
    const Bytes cert_hash(32, 0xAB);
    CredSspClient c({"User", "Domain", "Password"}, pubkey, cert_hash, "srv", counter());
    const auto first = parse_ts_request(c.start());
    CHECK(first && first->nego_token && first->nego_token->size() == 40);
    if (!first || !first->nego_token)
        return;
    const Bytes negotiate = *first->nego_token;
    // NbDomainName, NbComputerName, a timestamp (so the client sends a MIC)
    const Bytes av = hex(
        "02000c0044006f006d00610069006e00"
        "01000c00530065007200760065007200"
        "07000800 0011223344556677"
        "00000000");
    const uint32_t flags = kNtlmUnicode | kNtlmSign | kNtlmSeal | kNtlmNtlm | kNtlmAlwaysSign |
                           kNtlmExtendedSessionSecurity | kNtlmTargetInfo | kNtlmVersion | kNtlm128 |
                           kNtlmKeyExchange | kNtlm56;
    const Bytes chal = challenge_message(av, flags);
    TsRequest s1;
    s1.version = server_version;
    s1.nego_token = chal;
    Bytes out;
    std::string err;
    CHECK(c.receive(encode_ts_request(s1), &out, &err) == CredSspClient::Step::More);
    const auto m3 = parse_ts_request(out);
    CHECK(m3 && m3->nego_token && m3->pub_key_auth);
    if (!m3 || !m3->nego_token || !m3->pub_key_auth)
        return;
    CHECK(server_version >= 5 ? (m3->client_nonce && m3->client_nonce->size() == 32) : !m3->client_nonce);
    const Bytes& auth = *m3->nego_token;
    Reader ar(auth);
    ar.skip(12);
    const uint16_t lm_len = ar.u16le();
    ar.skip(2);
    const uint32_t lm_off = ar.u32le();
    const uint16_t nt_len = ar.u16le();
    ar.skip(2);
    const uint32_t nt_off = ar.u32le();
    ar.skip(24);
    const uint16_t ek_len = ar.u16le();
    ar.skip(2);
    const uint32_t ek_off = ar.u32le();
    CHECK(ar.ok() && lm_len == 24 && ek_len == 16 && nt_off + nt_len <= auth.size());
    CHECK(Bytes(auth.begin() + lm_off, auth.begin() + lm_off + 24) == Bytes(24, 0));  // LMv2 zero with a timestamp
    // the server's check of the NTLMv2 response
    const std::string pw = right_password ? "Password" : "Wrong";
    const Digest16 ntowf = ntowf_v2(pw, "User", "Domain");
    const ByteView nt(auth.data() + nt_off, nt_len);
    const ByteView temp = nt.subspan(16);
    Bytes sc = hex("0123456789abcdef");
    sc.insert(sc.end(), temp.begin(), temp.end());
    const Digest16 proof = hmac_md5(ByteView(ntowf.data(), 16), sc);
    const bool proof_ok = std::memcmp(proof.data(), nt.data(), 16) == 0;
    CHECK(proof_ok == right_password);
    // the time in temp is the server's timestamp
    CHECK(same(Bytes(temp.begin() + 8, temp.begin() + 16), hex("0011223344556677")));
    const Digest16 base = hmac_md5(ByteView(ntowf.data(), 16), ByteView(proof.data(), 16));
    Rc4 kx(ByteView(base.data(), 16));
    const Bytes ek = kx.apply(ByteView(auth.data() + ek_off, 16));
    CHECK(!same(base, ek));  // key exchange: a fresh random key, not the base key
    Digest16 exported{};
    std::memcpy(exported.data(), ek.data(), 16);
    // the MIC over the three messages with the MIC zeroed
    Bytes zeroed = auth;
    std::memset(zeroed.data() + 72, 0, 16);
    Bytes all = negotiate;
    all.insert(all.end(), chal.begin(), chal.end());
    all.insert(all.end(), zeroed.begin(), zeroed.end());
    const Digest16 mic = hmac_md5(ByteView(exported.data(), 16), all);
    CHECK((std::memcmp(mic.data(), auth.data() + 72, 16) == 0) == right_password);
    // the AV pairs the client added: MIC flag, channel bindings, target name
    const Digest16 cb = channel_binding_hash(cert_hash);
    CHECK(std::search(temp.begin(), temp.end(), cb.begin(), cb.end()) != temp.end());
    const Bytes mic_flag = hex("0600040002000000");  // MsvAvFlags: MIC present
    CHECK(std::search(temp.begin(), temp.end(), mic_flag.begin(), mic_flag.end()) != temp.end());
    const Bytes spn = utf16le("TERMSRV/srv");
    CHECK(std::search(temp.begin(), temp.end(), spn.begin(), spn.end()) != temp.end());
    NtlmSealer from_client(exported, true);
    NtlmSealer to_client(exported, false);
    const auto key = from_client.unseal(*m3->pub_key_auth);
    CHECK(key.has_value() == right_password);
    if (!right_password) {
        // the server refuses; the client says so in words
        TsRequest e;
        e.version = server_version;
        e.error_code = 0xC000006D;
        CHECK(c.receive(encode_ts_request(e), &out, &err) == CredSspClient::Step::Failed);
        CHECK(err.find("wrong user name or password") != std::string::npos);
        CHECK(c.server_error() == 0xC000006Du);
        return;
    }
    Bytes server_proof;
    if (server_version >= 5) {
        const char* cm = "CredSSP Client-To-Server Binding Hash";
        Bytes in(reinterpret_cast<const uint8_t*>(cm), reinterpret_cast<const uint8_t*>(cm) + std::strlen(cm) + 1);
        in.insert(in.end(), m3->client_nonce->begin(), m3->client_nonce->end());
        in.insert(in.end(), pubkey.begin(), pubkey.end());
        const auto h = sha256(in);
        CHECK(key && same(*key, Bytes(h.begin(), h.end())));
        const char* sm = "CredSSP Server-To-Client Binding Hash";
        Bytes sin(reinterpret_cast<const uint8_t*>(sm), reinterpret_cast<const uint8_t*>(sm) + std::strlen(sm) + 1);
        sin.insert(sin.end(), m3->client_nonce->begin(), m3->client_nonce->end());
        sin.insert(sin.end(), pubkey.begin(), pubkey.end());
        const auto sh = sha256(sin);
        server_proof.assign(sh.begin(), sh.end());
    } else {
        CHECK(key && *key == pubkey);
        server_proof = pubkey;
        server_proof[0]++;
    }
    if (bad_proof)
        server_proof.back() ^= 1;  // properly sealed, but for another key (a man in the middle)
    TsRequest s2;
    s2.version = server_version;
    s2.pub_key_auth = to_client.seal(server_proof);
    if (bad_proof) {
        CHECK(c.receive(encode_ts_request(s2), &out, &err) == CredSspClient::Step::Failed);
        CHECK(err.find("does not match") != std::string::npos);
        return;
    }
    CHECK(c.receive(encode_ts_request(s2), &out, &err) == CredSspClient::Step::Done);
    const auto m5 = parse_ts_request(out);
    CHECK(m5 && m5->auth_info);
    if (!m5 || !m5->auth_info)
        return;
    const auto creds = from_client.unseal(*m5->auth_info);
    CHECK(creds.has_value());
    if (creds)
        CHECK(*creds == encode_ts_password_credentials("Domain", "User", "Password"));
}

// a server whose pubKeyAuth proves another key (a man in the middle) is refused
void credssp_wrong_server_key()
{
    const Bytes pubkey = hex("3082010a0282010100c0ffee");
    CredSspClient c({"User", "", "Password"}, pubkey, {}, "srv", counter());
    const auto first = parse_ts_request(c.start());
    const Bytes av = hex("01000c005300650072007600650072000700080000112233445566770000 0000");
    const uint32_t flags = kNtlmUnicode | kNtlmSign | kNtlmSeal | kNtlmNtlm | kNtlmExtendedSessionSecurity |
                           kNtlm128 | kNtlmKeyExchange;
    TsRequest s1;
    s1.version = 6;
    s1.nego_token = challenge_message(av, flags);
    Bytes out;
    std::string err;
    CHECK(c.receive(encode_ts_request(s1), &out, &err) == CredSspClient::Step::More);
    TsRequest s2;
    s2.version = 6;
    s2.pub_key_auth = Bytes(48, 0x11);  // not sealed with the session's key
    CHECK(c.receive(encode_ts_request(s2), &out, &err) == CredSspClient::Step::Failed);
    CHECK(!err.empty());
}

}  // namespace

int main()
{
    md4_vectors();
    rc4_vectors();
    nlmp_v2_vectors();
    ts_request_der();
    credssp_exchange(true, 6);
    credssp_exchange(true, 3);
    credssp_exchange(false, 6);
    credssp_exchange(true, 6, true);
    credssp_exchange(true, 3, true);
    credssp_wrong_server_key();
    return test::result();
}
