// SPDX-License-Identifier: GPL-3.0-or-later
// proto/cliprdr: the messages byte for byte, the exchange in order, and
// refusal of what does not fit.
#include "proto/cliprdr.h"

#include "check.h"

using namespace urdpc;

namespace {

ByteView body_of(const Bytes& pdu) { return ByteView(pdu).subspan(8); }

void test_messages()
{
    CHECK_BYTES(cliprdr_monitor_ready(), test::from_hex("0100 0000 00000000"));
    CHECK_BYTES(cliprdr_caps(0x2E), test::from_hex("0700 0000 10000000 0100 0000 0100 0c00 02000000 2e000000"));
    CHECK_BYTES(cliprdr_format_list_response(true), test::from_hex("0300 0100 00000000"));
    CHECK_BYTES(cliprdr_format_list_response(false), test::from_hex("0300 0200 00000000"));
    CHECK_BYTES(cliprdr_format_data_request(13), test::from_hex("0400 0000 04000000 0d000000"));
    CHECK_BYTES(cliprdr_format_data_response(Bytes{1, 2}), test::from_hex("0500 0100 02000000 0102"));
    CHECK_BYTES(cliprdr_format_data_response(std::nullopt), test::from_hex("0500 0200 00000000"));
    // long names: id, UTF-16 name, NUL
    CHECK_BYTES(cliprdr_format_list({{13, ""}, {0xC0A1, "PNG"}}, true),
                test::from_hex("0200 0000 12000000 0d000000 0000 a1c00000 50004e004700 0000"));
    // short names: 32 bytes each
    const Bytes s = cliprdr_format_list({{0xC0A1, "PNG"}}, false);
    CHECK_EQ(s.size(), 8u + 36);
    const auto ps = parse_format_list(body_of(s), false, 0);
    CHECK(ps && ps->size() == 1 && (*ps)[0] == (ClipFormat{0xC0A1, "PNG"}));
    // ASCII short names
    Bytes a = test::from_hex("a1c00000");
    for (char c : std::string("PNG"))
        a.push_back(static_cast<uint8_t>(c));
    a.resize(36, 0);
    const auto pa = parse_format_list(a, false, kCbAsciiNames);
    CHECK(pa && (*pa)[0].name == "PNG");

    FileContentsRequest q;
    q.stream_id = 7;
    q.index = 2;
    q.flags = kFileContentsRange;
    q.position = 0x100000002ULL;
    q.requested = 4096;
    const Bytes qb = cliprdr_file_contents_request(q);
    CHECK_BYTES(qb, test::from_hex("0800 0000 18000000 07000000 02000000 02000000 02000000 01000000 00100000"));
    CHECK(parse_file_contents_request(body_of(qb)) == q);
    q.clip_data_id = 9;
    CHECK(parse_file_contents_request(body_of(cliprdr_file_contents_request(q))) == q);
    CHECK_BYTES(cliprdr_file_contents_response(7, Bytes{5}), test::from_hex("0900 0100 05000000 07000000 05"));
    CHECK_BYTES(cliprdr_file_contents_response(7, std::nullopt), test::from_hex("0900 0200 04000000 07000000"));
}

void test_parse_refusals()
{
    // header: short, length beyond the data; padding after the body is fine
    CHECK(!parse_cliprdr(test::from_hex("0100 0000 0000")));
    CHECK(!parse_cliprdr(test::from_hex("0400 0000 05000000 0d000000")));
    const auto padded = parse_cliprdr(test::from_hex("0400 0000 04000000 0d000000 00000000"));
    CHECK(padded && padded->body.size() == 4);
    // caps: no general set, a set shorter than its header, cut off
    CHECK(!parse_cliprdr_caps(test::from_hex("0000 0000")));
    CHECK(!parse_cliprdr_caps(test::from_hex("0100 0000 0100 0200")));
    CHECK(!parse_cliprdr_caps(test::from_hex("0100 0000 0100 0c00 0200")));
    const auto caps = parse_cliprdr_caps(test::from_hex("0200 0000 0900 0600 aaaa 0100 0c00 02000000 06000000"));
    CHECK(caps && *caps == 6);  // an unknown set skipped
    // long names without a NUL, an odd byte, short names not in 36s
    CHECK(!parse_format_list(test::from_hex("0d000000 4100"), true, 0));
    CHECK(!parse_format_list(test::from_hex("0d000000 41"), true, 0));
    CHECK(!parse_format_list(test::from_hex("0d000000"), true, 0));
    CHECK(!parse_format_list(Bytes(35, 0), false, 0));
    const auto empty = parse_format_list({}, true, 0);
    CHECK(empty && empty->empty());
    // too many formats
    Bytes many;
    for (int i = 0; i < 1100; i++) {
        const Bytes one = test::from_hex("0d000000 0000");
        many.insert(many.end(), one.begin(), one.end());
    }
    CHECK(!parse_format_list(many, true, 0));
    // file contents: short; both or neither of size/range
    CHECK(!parse_file_contents_request(test::from_hex("01000000")));
    CHECK(!parse_file_contents_request(
        test::from_hex("01000000 00000000 03000000 00000000 00000000 00000000")));
    CHECK(!parse_file_contents_request(
        test::from_hex("01000000 00000000 00000000 00000000 00000000 00000000")));
    CHECK(!parse_file_contents_response(test::from_hex("0100")));
    CHECK(!parse_format_data_request(test::from_hex("0d00")));
}

void test_offers_and_conversions()
{
    // the best format per kind, whatever the order
    const auto offers = clip_remote_offers({{kCfText, ""},
                                            {kCfDib, ""},
                                            {0xC123, "HTML Format"},
                                            {kCfUnicodeText, ""},
                                            {0xC124, "PNG"},
                                            {0xC125, "FileGroupDescriptorW"},
                                            {0xC126, "Rich Text Format"},
                                            {0xC127, "Something Else"},
                                            {kCfLocale, ""}});
    CHECK_EQ(offers.size(), 5u);
    for (const auto& o : offers) {
        if (o.kind == ClipKind::Text)
            CHECK_EQ(o.format_id, kCfUnicodeText);
        if (o.kind == ClipKind::Image)
            CHECK_EQ(o.format_id, 0xC124u);
        if (o.kind == ClipKind::Html)
            CHECK_EQ(o.format_id, 0xC123u);
    }
    CHECK(clip_remote_offers({{kCfOemText, ""}})[0].format_id == kCfOemText);
    CHECK(clip_remote_offers({{kCfDib, ""}, {kCfDibV5, ""}})[0].format_id == kCfDibV5);
    CHECK(clip_remote_offers({{99, ""}, {0xC000, "x"}}).empty());

    // text both ways
    ClipData t;
    t.kind = ClipKind::Text;
    t.text = "a\nb";
    const auto tw = clip_to_wire(kCfUnicodeText, t);
    CHECK(tw && *tw == clip_utf8_to_unicode_text("a\nb"));
    const auto tb = clip_from_wire({ClipKind::Text, kCfUnicodeText, ""}, *tw);
    CHECK(tb && tb->text == "a\nb");
    const Bytes ansi = {'h', 'i', 0};
    CHECK(clip_from_wire({ClipKind::Text, kCfText, ""}, ansi)->text == "hi");
    // the data must be of the kind the format stands for
    CHECK(!clip_to_wire(kOurHtmlId, t));
    CHECK(!clip_to_wire(12345, t));
    // HTML
    ClipData h;
    h.kind = ClipKind::Html;
    h.text = "<i>x</i>";
    const auto hw = clip_to_wire(kOurHtmlId, h);
    CHECK(hw && clip_from_wire({ClipKind::Html, 1, "HTML Format"}, *hw)->text == "<i>x</i>");
    const Bytes raw = {'<', 'p', '>'};
    CHECK(clip_from_wire({ClipKind::Html, 1, "text/html"}, raw)->text == "<p>");
    CHECK(!clip_from_wire({ClipKind::Html, 1, "HTML Format"}, raw));
    // RTF: must look like RTF; trailing NULs dropped
    const std::string rtf = "{\\rtf1 x}";
    Bytes rb(rtf.begin(), rtf.end());
    rb.push_back(0);
    const auto r = clip_from_wire({ClipKind::Rtf, 1, "Rich Text Format"}, rb);
    CHECK(r && std::string(r->bytes.begin(), r->bytes.end()) == rtf);
    CHECK(!clip_from_wire({ClipKind::Rtf, 1, "Rich Text Format"}, raw));
    // images: PNG in, DIB, DIBV5 and PNG out, and back
    ClipImage img;
    img.width = 3;
    img.height = 2;
    for (int i = 0; i < 6; i++)
        img.rgba.insert(img.rgba.end(), {static_cast<uint8_t>(i * 40), 20, 30, 255});
    ClipData im;
    im.kind = ClipKind::Image;
    im.bytes = clip_png_encode(img);
    for (const uint32_t id : {static_cast<uint32_t>(kOurPngId), static_cast<uint32_t>(kCfDibV5), static_cast<uint32_t>(kCfDib)}) {
        const auto w = clip_to_wire(id, im);
        CHECK(w && !w->empty());
        if (!w)
            continue;
        const auto back = clip_from_wire({ClipKind::Image, id, id == kOurPngId ? "PNG" : ""}, *w);
        CHECK(back);
        if (back) {
            const auto dec = clip_image_file_decode(back->bytes.data(), back->bytes.size());
            CHECK(dec && dec->rgba == img.rgba);
        }
    }
    CHECK(!clip_from_wire({ClipKind::Image, kCfDib, ""}, raw));
    CHECK(!clip_from_wire({ClipKind::Image, 1, "PNG"}, raw));
    ClipData bad_img;
    bad_img.kind = ClipKind::Image;
    bad_img.bytes = raw;
    CHECK(!clip_to_wire(kCfDib, bad_img));
    // files
    ClipData f;
    f.kind = ClipKind::Files;
    f.files.resize(1);
    f.files[0].path = "a.txt";
    f.files[0].size = 3;
    f.files[0].has_size = true;
    const auto fw = clip_to_wire(kOurFileGroupId, f);
    CHECK(fw && clip_from_wire({ClipKind::Files, 1, "FileGroupDescriptorW"}, *fw)->files[0].path == "a.txt");
    f.files[0].path = "../a";
    CHECK(!clip_to_wire(kOurFileGroupId, f));
}

struct Recorder
{
    std::vector<std::vector<ClipKind>> remote;
    std::vector<std::pair<uint64_t, ClipKind>> asked;
    std::vector<std::pair<uint64_t, std::optional<ClipData>>> data;
    std::vector<FileContentsRequest> file_asks;
    std::vector<std::pair<uint32_t, std::optional<Bytes>>> file_data;

    CliprdrClient::Handlers handlers()
    {
        CliprdrClient::Handlers h;
        h.on_remote_formats = [this](const std::vector<ClipKind>& k) { remote.push_back(k); };
        h.on_data_request = [this](uint64_t s, ClipKind k) { asked.emplace_back(s, k); };
        h.on_data = [this](uint64_t id, std::optional<ClipData> d) { data.emplace_back(id, std::move(d)); };
        h.on_file_contents_request = [this](const FileContentsRequest& q) { file_asks.push_back(q); };
        h.on_file_contents = [this](uint32_t s, std::optional<Bytes> b) { file_data.emplace_back(s, std::move(b)); };
        return h;
    }
};

Bytes server_caps(uint32_t flags) { return cliprdr_caps(flags); }

void test_exchange()
{
    Recorder rec;
    CliprdrClient c(rec.handlers());
    std::vector<Bytes> out;
    // a local change before the channel is up: remembered, not sent
    c.local_changed({ClipKind::Text}, &out);
    CHECK(out.empty());
    CHECK(c.receive(server_caps(kCbUseLongFormatNames), &out));
    CHECK(out.empty());
    CHECK(c.receive(cliprdr_monitor_ready(), &out));
    CHECK(c.ready());
    CHECK_EQ(out.size(), 2u);
    if (out.size() == 2) {
        CHECK_BYTES(out[0], cliprdr_caps(kCbUseLongFormatNames | kCbStreamFileclipEnabled | kCbFileclipNoFilePaths |
                                         kCbHugeFileSupportEnabled));
        CHECK_BYTES(out[1], cliprdr_format_list({{kCfUnicodeText, ""}}, true));
    }
    out.clear();
    CHECK(c.receive(cliprdr_format_list_response(true), &out));
    CHECK(out.empty());

    // the server asks for our text twice and for something we do not
    // have: answered in order, whatever order we provide in
    CHECK(c.receive(cliprdr_format_data_request(kCfUnicodeText), &out));
    CHECK(c.receive(cliprdr_format_data_request(kOurPngId), &out));
    CHECK(c.receive(cliprdr_format_data_request(kCfUnicodeText), &out));
    CHECK(out.empty());  // the first waits for us
    CHECK_EQ(rec.asked.size(), 2u);
    ClipData t;
    t.kind = ClipKind::Text;
    t.text = "x";
    if (rec.asked.size() == 2) {
        c.provide(rec.asked[1].first, t, &out);
        CHECK(out.empty());
        c.provide(rec.asked[0].first, t, &out);
        CHECK_EQ(out.size(), 3u);
        if (out.size() == 3) {
            CHECK_BYTES(out[0], cliprdr_format_data_response(clip_utf8_to_unicode_text("x")));
            CHECK_BYTES(out[1], cliprdr_format_data_response(std::nullopt));
            CHECK_BYTES(out[2], cliprdr_format_data_response(clip_utf8_to_unicode_text("x")));
        }
        // answering again changes nothing
        out.clear();
        c.provide(rec.asked[0].first, t, &out);
        CHECK(out.empty());
    }
    out.clear();

    // the server's clipboard: text and an image
    CHECK(c.receive(cliprdr_format_list({{kCfUnicodeText, ""}, {kCfDib, ""}, {0xC200, "PNG"}}, true), &out));
    CHECK_EQ(out.size(), 1u);
    CHECK_BYTES(out[0], cliprdr_format_list_response(true));
    CHECK(rec.remote.size() == 1 && rec.remote[0].size() == 2);
    out.clear();
    CHECK(!c.request_data(ClipKind::Html, &out));
    const auto r1 = c.request_data(ClipKind::Text, &out);
    const auto r2 = c.request_data(ClipKind::Image, &out);
    CHECK(r1 && r2);
    CHECK_EQ(out.size(), 1u);  // one on the wire at a time
    CHECK_BYTES(out[0], cliprdr_format_data_request(kCfUnicodeText));
    out.clear();
    CHECK(c.receive(cliprdr_format_data_response(clip_utf8_to_unicode_text("hi")), &out));
    CHECK(rec.data.size() == 1 && rec.data[0].first == *r1 && rec.data[0].second &&
          rec.data[0].second->text == "hi");
    CHECK_EQ(out.size(), 1u);
    CHECK_BYTES(out[0], cliprdr_format_data_request(0xC200));
    out.clear();
    // refused
    CHECK(c.receive(cliprdr_format_data_response(std::nullopt), &out));
    CHECK(rec.data.size() == 2 && rec.data[1].first == *r2 && !rec.data[1].second);
    // an answer nobody asked for: ignored
    CHECK(c.receive(cliprdr_format_data_response(Bytes{1}), &out));
    CHECK_EQ(rec.data.size(), 2u);

    // queued requests die with a new list; the one on the wire is answered
    const auto r3 = c.request_data(ClipKind::Text, &out);
    const auto r4 = c.request_data(ClipKind::Image, &out);
    out.clear();
    CHECK(c.receive(cliprdr_format_list({{kCfUnicodeText, ""}}, true), &out));
    CHECK(rec.data.size() == 3 && rec.data[2].first == *r4 && !rec.data[2].second);
    CHECK(c.receive(cliprdr_format_data_response(clip_utf8_to_unicode_text("z")), &out));
    CHECK(rec.data.size() == 4 && rec.data[3].first == *r3 && rec.data[3].second->text == "z");

    // files: the server's file contents requests reach us only while we
    // offer files; refused at once otherwise
    out.clear();
    FileContentsRequest q;
    q.stream_id = 3;
    q.flags = kFileContentsSize;
    CHECK(c.receive(cliprdr_file_contents_request(q), &out));
    CHECK(rec.file_asks.empty());
    CHECK_EQ(out.size(), 1u);
    CHECK_BYTES(out[0], cliprdr_file_contents_response(3, std::nullopt));
    out.clear();
    c.local_changed({ClipKind::Files}, &out);
    CHECK_EQ(out.size(), 1u);
    out.clear();
    CHECK(c.receive(cliprdr_file_contents_request(q), &out));
    CHECK(rec.file_asks.size() == 1 && rec.file_asks[0] == q && out.empty());
    c.provide_file_contents(3, Bytes{1, 2}, &out);
    CHECK_BYTES(out[0], cliprdr_file_contents_response(3, Bytes{1, 2}));
    // the drop effect is answered here: copy
    out.clear();
    CHECK(c.receive(cliprdr_format_data_request(0xC0A5), &out));
    CHECK_EQ(out.size(), 1u);
    CHECK_BYTES(out[0], cliprdr_format_data_response(Bytes{1, 0, 0, 0}));
    // a malformed file contents request: refused by its stream id
    out.clear();
    CHECK(c.receive(cliprdr_pdu(kCbFileContentsRequest, 0, test::from_hex("09000000")), &out));
    CHECK_BYTES(out[0], cliprdr_file_contents_response(9, std::nullopt));
    // file contents from the server
    CHECK(c.receive(cliprdr_file_contents_response(4, Bytes{7}), &out));
    CHECK(c.receive(cliprdr_file_contents_response(5, std::nullopt), &out));
    CHECK(rec.file_data.size() == 2 && rec.file_data[0].second == Bytes{7} && !rec.file_data[1].second);

    // protocol errors end the channel
    CHECK(!c.receive(test::from_hex("0200"), &out));
    CHECK(!c.receive(cliprdr_pdu(kCbFormatDataRequest, 0, test::from_hex("01")), &out));
    CHECK(!c.receive(cliprdr_pdu(kCbFormatList, 0, test::from_hex("0d000000 4100")), &out));
    // unknown messages: ignored
    CHECK(c.receive(cliprdr_pdu(0x00FF, 0, {}), &out));
}

void test_short_names_and_flood()
{
    Recorder rec;
    CliprdrClient c(rec.handlers());
    std::vector<Bytes> out;
    c.local_changed({ClipKind::Text}, &out);
    CHECK(c.receive(server_caps(0), &out));  // no long names
    CHECK(c.receive(cliprdr_monitor_ready(), &out));
    CHECK_EQ(out.size(), 2u);
    if (out.size() == 2)
        CHECK_EQ(out[1].size(), 8u + 36);
    out.clear();
    CHECK(c.receive(cliprdr_format_list_response(true), &out));
    CHECK(c.receive(cliprdr_format_list({{0xC300, "HTML Format"}}, false), &out));
    CHECK(rec.remote.size() == 1 && rec.remote[0] == std::vector<ClipKind>{ClipKind::Html});
    // requests we never answer: after 64 waiting, the rest refused (in order)
    out.clear();
    for (int i = 0; i < 70; i++)
        CHECK(c.receive(cliprdr_format_data_request(kCfUnicodeText), &out));
    CHECK_EQ(rec.asked.size(), 64u);
    CHECK(out.empty());
    for (const auto& a : rec.asked)
        c.provide(a.first, std::nullopt, &out);
    CHECK_EQ(out.size(), 70u);
}

// Both clipboards change at once (at the start: the client offers its own
// while the server's list is on the way): the server's list was sent before
// it had ours, and ours replaces its clipboard there. Taking the server's
// here would swap the two; ours wins on both sides.
void test_crossing_lists()
{
    Recorder rec;
    CliprdrClient c(rec.handlers());
    std::vector<Bytes> out;
    c.local_changed({ClipKind::Text}, &out);
    CHECK(c.receive(server_caps(kCbUseLongFormatNames), &out));
    CHECK(c.receive(cliprdr_monitor_ready(), &out));
    out.clear();
    CHECK(c.receive(cliprdr_format_list({{kCfUnicodeText, ""}}, true), &out));
    CHECK_EQ(out.size(), 1u);  // answered all the same
    CHECK_BYTES(out[0], cliprdr_format_list_response(true));
    CHECK(rec.remote.empty());
    out.clear();
    CHECK(!c.request_data(ClipKind::Text, &out));
    // once ours is answered, the server's lists count again
    CHECK(c.receive(cliprdr_format_list_response(true), &out));
    CHECK(c.receive(cliprdr_format_list({{kCfUnicodeText, ""}}, true), &out));
    CHECK_EQ(rec.remote.size(), 1u);
    // two of ours out, one answered: still crossing
    c.local_changed({ClipKind::Image}, &out);
    c.local_changed({ClipKind::Text}, &out);
    CHECK(c.receive(cliprdr_format_list_response(true), &out));
    CHECK(c.receive(cliprdr_format_list({{0xC300, "HTML Format"}}, true), &out));
    CHECK_EQ(rec.remote.size(), 1u);
    CHECK(c.receive(cliprdr_format_list_response(true), &out));
    CHECK(c.receive(cliprdr_format_list({{0xC300, "HTML Format"}}, true), &out));
    CHECK(rec.remote.size() == 2 && rec.remote[1] == std::vector<ClipKind>{ClipKind::Html});
    // an empty list of ours does not hold the server's back: it has nothing
    // to replace, the server keeps its clipboard
    c.local_changed({}, &out);
    CHECK(c.receive(cliprdr_format_list({{kCfUnicodeText, ""}}, true), &out));
    CHECK_EQ(rec.remote.size(), 3u);
    // the empty start: the server's list is taken at once
    Recorder rec2;
    CliprdrClient c2(rec2.handlers());
    CHECK(c2.receive(server_caps(kCbUseLongFormatNames), &out));
    CHECK(c2.receive(cliprdr_monitor_ready(), &out));
    CHECK(c2.receive(cliprdr_format_list({{kCfUnicodeText, ""}}, true), &out));
    CHECK_EQ(rec2.remote.size(), 1u);
}

}  // namespace

int main()
{
    test_crossing_lists();
    test_messages();
    test_parse_refusals();
    test_offers_and_conversions();
    test_exchange();
    test_short_names_and_flood();
    return test::result();
}
