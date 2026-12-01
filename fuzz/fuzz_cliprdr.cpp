// SPDX-License-Identifier: GPL-3.0-or-later
// The clipboard channel: every parser on the input, the data conversions
// (wire to desktop terms and back), and CliprdrClient driven by any
// sequence of server messages (raw or well-formed with fuzzed bodies) and
// local calls. Checks: everything we send parses, nothing we send is over
// the bounds, and every data request of the server is answered exactly
// once, in order.
#include <map>
#include <memory>

#include "proto/cliprdr.h"

using namespace urdpc;

#define MUST(c)               \
    do {                      \
        if (!(c))             \
            __builtin_trap(); \
    } while (0)

namespace {

struct Input
{
    const uint8_t* p;
    size_t n;
    bool empty() const { return n == 0; }
    uint8_t u8()
    {
        if (!n)
            return 0;
        n--;
        return *p++;
    }
    uint32_t u32()
    {
        uint32_t v = 0;
        for (int i = 0; i < 4; i++)
            v |= static_cast<uint32_t>(u8()) << (8 * i);
        return v;
    }
    Bytes bytes()
    {
        size_t len = u8();
        if (len == 255)
            len = u32() % 65536;
        len = std::min(len, n);
        Bytes b(p, p + len);
        p += len;
        n -= len;
        return b;
    }
};

const ClipKind kKinds[] = {ClipKind::Text, ClipKind::Html, ClipKind::Rtf, ClipKind::Image, ClipKind::Files};
const uint32_t kFormatIds[] = {kCfText,     kCfOemText, kCfUnicodeText, kCfDib,  kCfDibV5, kOurHtmlId,
                               kOurPngId,   kOurRtfId,  kOurFileGroupId, 0xC0A5, 0xC100,   0};
const char* const kNames[] = {"", "HTML Format", "PNG", "Rich Text Format", "FileGroupDescriptorW", "image/png",
                              "text/html", "JFIF", "GIF", "FileContents", "x"};

std::vector<ClipKind> some_kinds(Input& in)
{
    std::vector<ClipKind> k;
    const uint8_t mask = in.u8();
    for (int i = 0; i < 5; i++)
        if (mask & (1 << i))
            k.push_back(kKinds[i]);
    return k;
}

ClipData some_data(Input& in)
{
    ClipData d;
    d.kind = kKinds[in.u8() % 5];
    const Bytes b = in.bytes();
    switch (d.kind) {
    case ClipKind::Text:
    case ClipKind::Html:
        d.text.assign(b.begin(), b.end());
        break;
    case ClipKind::Rtf:
    case ClipKind::Image:
        d.bytes = b;
        if (d.kind == ClipKind::Image && (in.u8() & 1)) {
            // a real PNG now and then, so the DIB encoders run
            ClipImage img;
            img.width = 1 + in.u8() % 16;
            img.height = 1 + in.u8() % 16;
            img.rgba.assign(static_cast<size_t>(img.width) * img.height * 4, in.u8());
            d.bytes = clip_png_encode(img);
        }
        break;
    case ClipKind::Files: {
        const uint8_t n = in.u8() % 4;
        for (uint8_t i = 0; i < n; i++) {
            ClipFile f;
            static const char* const names[] = {"a", "a/b", "d", "..", "x.txt", "", "a\\b"};
            f.path = names[in.u8() % 7];
            f.directory = in.u8() & 1;
            f.size = in.u32();
            f.has_size = in.u8() & 1;
            d.files.push_back(f);
        }
        break;
    }
    }
    return d;
}

void check_out(const std::vector<Bytes>& out, size_t* data_responses)
{
    for (const auto& m : out) {
        const auto pdu = parse_cliprdr(m);
        MUST(pdu);
        MUST(m.size() <= kMaxClipBytes + 64);
        if (pdu->type == kCbFormatDataResponse)
            (*data_responses)++;
        if (pdu->type == kCbFormatList)
            MUST(parse_format_list(pdu->body, true, pdu->flags) || parse_format_list(pdu->body, false, pdu->flags));
        if (pdu->type == kCbFileContentsRequest)
            MUST(parse_file_contents_request(pdu->body));
        if (pdu->type == kCbFileContentsResponse)
            MUST(parse_file_contents_response(pdu->body));
    }
}

void parsers(ByteView b)
{
    if (const auto pdu = parse_cliprdr(b))
        (void)pdu->body.size();
    (void)parse_cliprdr_caps(b);
    for (const uint16_t flags : {uint16_t(0), uint16_t(kCbAsciiNames)}) {
        (void)parse_format_list(b, false, flags);
        if (const auto l = parse_format_list(b, true, flags)) {
            // what the server offers, and its data from the same bytes
            for (const auto& o : clip_remote_offers(*l)) {
                if (const auto d = clip_from_wire(o, b)) {
                    for (const uint32_t id : kFormatIds)
                        (void)clip_to_wire(id, *d);
                }
            }
        }
    }
    (void)parse_format_data_request(b);
    (void)parse_file_contents_request(b);
    (void)parse_file_contents_response(b);
    // the data as every format the server may offer
    for (const uint32_t id : kFormatIds)
        for (const char* name : kNames) {
            RemoteOffer o;
            o.format_id = id;
            o.format_name = name;
            for (const ClipKind k : kKinds) {
                o.kind = k;
                if (const auto d = clip_from_wire(o, b)) {
                    MUST(d->kind == k);
                    if (k == ClipKind::Image)
                        MUST(clip_image_file_decode(d->bytes.data(), d->bytes.size()));
                    for (const uint32_t to : kFormatIds)
                        if (const auto w = clip_to_wire(to, *d))
                            MUST(w->size() <= kMaxClipBytes);
                }
            }
        }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 1)
        return 0;
    // the first byte picks: the parsers on the rest, or the client
    if (data[0] & 1) {
        parsers(ByteView(data + 1, size - 1));
        return 0;
    }
    Input in{data + 1, size - 1};
    std::vector<uint64_t> asked;  // serials of the server's requests
    size_t data_requests = 0;     // accepted by the client
    size_t data_responses = 0;
    std::vector<uint32_t> file_asks;
    CliprdrClient::Handlers h;
    h.on_data_request = [&](uint64_t s, ClipKind) { asked.push_back(s); };
    h.on_file_contents_request = [&](const FileContentsRequest& q) { file_asks.push_back(q.stream_id); };
    auto client = std::make_unique<CliprdrClient>(h);
    // a message from the server; data requests it took are counted
    auto recv = [&](const Bytes& msg, std::vector<Bytes>* out) {
        const bool ok = client->receive(msg, out);
        const auto pdu = parse_cliprdr(msg);
        if (ok && pdu && pdu->type == kCbFormatDataRequest)
            data_requests++;
        return ok;
    };
    int steps = 0;
    while (!in.empty() && steps++ < 300) {
        std::vector<Bytes> out;
        bool ok = true;
        switch (in.u8() % 9) {
        case 0:
            ok = recv(in.bytes(), &out);
            break;
        case 1: {
            // a well-formed header with a fuzzed body
            static const uint16_t types[] = {kCbMonitorReady, kCbFormatList, kCbFormatListResponse,
                                             kCbFormatDataRequest, kCbFormatDataResponse, kCbClipCaps,
                                             kCbFileContentsRequest, kCbFileContentsResponse, kCbLockClipdata};
            const uint16_t type = types[in.u8() % 9];
            const uint16_t flags = static_cast<uint16_t>(in.u8() & 7);
            ok = recv(cliprdr_pdu(type, flags, in.bytes()), &out);
            break;
        }
        case 2: {
            // the start: caps (long names or not) and Monitor Ready
            const uint32_t f = (in.u8() & 1) ? kCbUseLongFormatNames : 0;
            ok = client->receive(cliprdr_caps(f), &out) && client->receive(cliprdr_monitor_ready(), &out);
            break;
        }
        case 3:
            client->local_changed(some_kinds(in), &out);
            break;
        case 4: {
            uint64_t serial = in.u32() % 8;
            if (!asked.empty() && (in.u8() & 1))
                serial = asked[in.u8() % asked.size()];
            if (in.u8() & 1)
                client->provide(serial, some_data(in), &out);
            else
                client->provide(serial, std::nullopt, &out);
            break;
        }
        case 5:
            (void)client->request_data(kKinds[in.u8() % 5], &out);
            break;
        case 6: {
            FileContentsRequest r;
            r.stream_id = in.u32();
            r.index = in.u32() % 16;
            r.flags = 1 + in.u8() % 2;  // as ClipSync sends: size or range
            r.position = in.u32();
            r.requested = in.u32();
            client->request_file_contents(r, &out);
            break;
        }
        case 7: {
            uint32_t sid = in.u32();
            if (!file_asks.empty() && (in.u8() & 1))
                sid = file_asks[in.u8() % file_asks.size()];
            if (in.u8() & 1)
                client->provide_file_contents(sid, in.bytes(), &out);
            else
                client->provide_file_contents(sid, std::nullopt, &out);
            break;
        }
        case 8: {
            // a well-formed data request for one of our formats
            const uint32_t id = kFormatIds[in.u8() % (sizeof(kFormatIds) / sizeof(kFormatIds[0]))];
            ok = recv(cliprdr_format_data_request(id), &out);
            break;
        }
        }
        check_out(out, &data_responses);
        if (!ok) {
            // a protocol error ends the channel: a fresh one
            client = std::make_unique<CliprdrClient>(h);
            asked.clear();
            data_requests = data_responses = 0;
        }
    }
    // everything still waiting answered: then each request has its response
    std::vector<Bytes> out;
    for (const uint64_t s : asked)
        client->provide(s, std::nullopt, &out);
    check_out(out, &data_responses);
    MUST(data_responses == data_requests);
    return 0;
}
