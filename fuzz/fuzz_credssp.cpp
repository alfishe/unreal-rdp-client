// SPDX-License-Identifier: GPL-3.0-or-later
// CredSSP and NTLM from a hostile server: TSRequest parsing (what parses
// re-encodes to a TSRequest that parses the same), message_length on any
// prefix, NTLM CHALLENGE handling, unsealing of any token, and the client's
// whole exchange fed a sequence of messages cut from the input.
#include <cstdlib>

#include "proto/credssp.h"
#include "proto/ntlm.h"

using namespace urdpc;

#define MUST(c)                \
    do {                       \
        if (!(c))              \
            __builtin_trap();  \
    } while (0)

namespace {

void counter(uint8_t* p, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        p[i] = static_cast<uint8_t>(i * 7 + 1);
}

bool same(const TsRequest& a, const TsRequest& b)
{
    return a.version == b.version && a.nego_token == b.nego_token && a.auth_info == b.auth_info &&
           a.pub_key_auth == b.pub_key_auth && a.error_code == b.error_code && a.client_nonce == b.client_nonce;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    const ByteView in(data, size);

    if (const auto r = parse_ts_request(in)) {
        const auto again = parse_ts_request(encode_ts_request(*r));
        MUST(again && same(*r, *again));
    }
    if (const auto len = CredSspClient::message_length(in))
        MUST(*len == 0 || *len >= 2);

    {
        NtlmClient c({"user", "dom", "pw"}, counter);
        c.set_target_name("TERMSRV/h");
        c.set_cert_hash(Bytes(32, 1));
        (void)c.negotiate();
        std::string err;
        const auto auth = c.authenticate(in, &err);
        if (!auth)
            MUST(!err.empty());
        if (auth) {
            MUST(auth->size() >= 88 && c.client_sealer() && c.server_sealer());
            (void)c.server_sealer()->unseal(in);
        }
    }
    {
        Digest16 k{};
        NtlmSealer s(k, false);
        (void)s.unseal(in);
    }
    {
        // the exchange: messages one after another, cut with message_length
        CredSspClient c({"user", "", "pw"}, Bytes(20, 3), Bytes(32, 4), "h", counter);
        (void)c.start();
        size_t off = 0;
        for (int i = 0; i < 4 && off < size; ++i) {
            const ByteView rest = in.subspan(off);
            const auto len = CredSspClient::message_length(rest);
            if (!len || *len == 0 || *len > rest.size())
                break;
            Bytes out;
            std::string err;
            const auto step = c.receive(rest.subspan(0, *len), &out, &err);
            off += *len;
            if (step == CredSspClient::Step::Failed) {
                MUST(!err.empty());
                break;
            }
            MUST(!out.empty());
            MUST(parse_ts_request(out).has_value());
            if (step == CredSspClient::Step::Done)
                break;
        }
    }
    return 0;
}
