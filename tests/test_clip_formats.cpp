// SPDX-License-Identifier: GPL-3.0-or-later
// proto/clip_formats: exact encodings, round trips, and refusal of bad data.
#include "proto/clip_formats.h"

#include <cstring>
#include <string>
#include <vector>

#include "check.h"

using namespace urdpc;

namespace {

using Bytes = std::vector<uint8_t>;

Bytes b(std::initializer_list<int> v)
{
    Bytes o;
    for (int x : v)
        o.push_back(static_cast<uint8_t>(x));
    return o;
}

Bytes u16(std::u16string_view s, bool nul = true)
{
    Bytes o;
    for (char16_t c : s) {
        o.push_back(static_cast<uint8_t>(c));
        o.push_back(static_cast<uint8_t>(c >> 8));
    }
    if (nul) {
        o.push_back(0);
        o.push_back(0);
    }
    return o;
}

void le32(Bytes* o, size_t at, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        (*o)[at + i] = static_cast<uint8_t>(v >> (8 * i));
}

void test_text()
{
    // ASCII, line ends, a 2-, 3- and 4-byte sequence
    CHECK(clip_utf8_to_unicode_text("a\nb") == u16(u"a\r\nb"));
    CHECK(clip_utf8_to_unicode_text("a\r\nb") == u16(u"a\r\nb"));  // no doubled CR
    CHECK(clip_utf8_to_unicode_text("") == u16(u""));
    CHECK(clip_utf8_to_unicode_text("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80") == u16(u"\u00E9\u20AC\U0001F600"));
    // invalid UTF-8: each bad byte a U+FFFD; overlong, surrogate, too big, truncated
    CHECK(clip_utf8_to_unicode_text("\xC0\xAF") == u16(u"\uFFFD\uFFFD"));
    CHECK(clip_utf8_to_unicode_text("\xED\xA0\x80") == u16(u"\uFFFD\uFFFD\uFFFD"));
    CHECK(clip_utf8_to_unicode_text("\xF4\x90\x80\x80") == u16(u"\uFFFD\uFFFD\uFFFD\uFFFD"));
    CHECK(clip_utf8_to_unicode_text("x\xE2\x82") == u16(u"x\uFFFD\uFFFD"));
    CHECK(clip_utf8_to_unicode_text("\xFF") == u16(u"\uFFFD"));
    // stops at a NUL
    CHECK(clip_utf8_to_unicode_text(std::string_view("ab\0cd", 5)) == u16(u"ab"));

    const Bytes t = u16(u"x\r\ny\u00E9\U0001F600");
    CHECK(clip_unicode_text_to_utf8(t.data(), t.size()) == "x\ny\xC3\xA9\xF0\x9F\x98\x80");
    // no NUL at all, an odd byte, a lone CR kept
    const Bytes t2 = u16(u"a\rb", false);
    Bytes t3 = t2;
    t3.push_back('z');
    CHECK(clip_unicode_text_to_utf8(t2.data(), t2.size()) == "a\rb");
    CHECK(clip_unicode_text_to_utf8(t3.data(), t3.size()) == "a\rb");
    // unpaired surrogates: high at the end, high before a non-low, lone low
    const Bytes s1 = u16(u"a\xD800", false), s2 = u16(u"\xD800z"), s3 = u16(u"\xDC00");
    CHECK(clip_unicode_text_to_utf8(s1.data(), s1.size()) == "a\xEF\xBF\xBD");
    CHECK(clip_unicode_text_to_utf8(s2.data(), s2.size()) == "\xEF\xBF\xBDz");
    CHECK(clip_unicode_text_to_utf8(s3.data(), s3.size()) == "\xEF\xBF\xBD");
    CHECK(clip_unicode_text_to_utf8(nullptr, 0).empty());

    const Bytes a = b({'h', 'i', 0xE9, '\r', '\n', 0, 'x'});
    CHECK(clip_ansi_text_to_utf8(a.data(), a.size()) == "hi\xC3\xA9\n");
    CHECK(clip_valid_utf8(std::string_view("a\0b\xFF", 4)) == "ab\xEF\xBF\xBD");
}

void test_html()
{
    const std::string cf = clip_html_to_cf_html("<b>hi</b>");
    // the offsets point where they say
    const auto num = [&](const char* key) {
        const size_t p = cf.find(key);
        return std::stoul(cf.substr(p + std::strlen(key), 10));
    };
    CHECK(cf.rfind("Version:0.9\r\n", 0) == 0);
    CHECK(cf.substr(num("StartFragment:"), num("EndFragment:") - num("StartFragment:")) == "<b>hi</b>");
    CHECK(cf.substr(num("StartHTML:"), 6) == "<html>");
    CHECK(num("EndHTML:") == cf.size());
    const auto back = clip_cf_html_to_html(reinterpret_cast<const uint8_t*>(cf.data()), cf.size());
    CHECK(back && *back == "<b>hi</b>");

    // Windows' own, fragment within a document; StartHTML -1 allowed
    const std::string w2 = "Version:1.0\r\nStartHTML:-1\r\nEndHTML:-1\r\nStartFragment:0000000092\r\n"
                           "EndFragment:0000000097\r\n<a>hello</a>";
    CHECK(w2.find("hello") == 92);
    const auto f = clip_cf_html_to_html(reinterpret_cast<const uint8_t*>(w2.data()), w2.size());
    CHECK(f && *f == "hello");
    // only StartHTML/EndHTML
    const std::string h = "StartHTML:0000000042\r\nEndHTML:0000000050\r\n<p>x</p>";
    CHECK(h.find('<') == 42);
    const auto g = clip_cf_html_to_html(reinterpret_cast<const uint8_t*>(h.data()), h.size());
    CHECK(g && *g == "<p>x</p>");
    // offsets beyond the data, reversed, garbage numbers, no header
    for (const std::string& bad : {
             std::string("StartFragment:10\r\nEndFragment:9999\r\n<a>"),
             std::string("StartFragment:20\r\nEndFragment:10\r\n<aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa>"),
             std::string("StartFragment:1x\r\nEndFragment:2\r\n<a>"),
             std::string("StartFragment:99999999999999999999\r\nEndFragment:2\r\n<a>"),
             std::string("<html>no header</html>"),
             std::string(""),
             std::string("StartFragment:-5\r\nEndFragment:2\r\n<a>"),
         })
        CHECK(!clip_cf_html_to_html(reinterpret_cast<const uint8_t*>(bad.data()), bad.size()));
    // invalid UTF-8 in the fragment is made valid
    const std::string u = clip_html_to_cf_html("a\xFF");
    const auto uu = clip_cf_html_to_html(reinterpret_cast<const uint8_t*>(u.data()), u.size());
    CHECK(uu && *uu == "a\xEF\xBF\xBD");
}

ClipImage test_image(uint32_t w, uint32_t h)
{
    ClipImage img;
    img.width = w;
    img.height = h;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            img.rgba.push_back(static_cast<uint8_t>(x * 40));
            img.rgba.push_back(static_cast<uint8_t>(y * 50));
            img.rgba.push_back(static_cast<uint8_t>(x * 7 + y * 11));
            img.rgba.push_back(static_cast<uint8_t>(x == 0 ? 0 : (x == 1 ? 128 : 255)));
        }
    return img;
}

void test_dib()
{
    const ClipImage img = test_image(5, 3);
    // V5 keeps alpha, exactly
    const Bytes v5 = clip_dibv5_encode(img);
    CHECK_EQ(v5.size(), 124u + 5 * 3 * 4);
    const auto d5 = clip_dib_decode(v5.data(), v5.size());
    CHECK(d5 && d5->width == 5 && d5->height == 3 && d5->rgba == img.rgba);
    // DIB: 24 bits, alpha onto white, rows padded to 4 bytes
    const Bytes dib = clip_dib_encode(img);
    CHECK_EQ(dib.size(), 40u + 16 * 3);
    const auto d = clip_dib_decode(dib.data(), dib.size());
    CHECK(d && d->width == 5 && d->height == 3);
    if (d) {
        for (uint32_t i = 0; i < 15; i++) {
            const uint32_t a = img.rgba[4 * i + 3];
            for (int c = 0; c < 3; c++)
                CHECK_EQ(d->rgba[4 * i + c], (img.rgba[4 * i + c] * a + 255 * (255 - a) + 127) / 255);
            CHECK_EQ(d->rgba[4 * i + 3], 255);
        }
    }
    // the header's fields
    CHECK_EQ(dib[0], 40);
    CHECK_EQ(dib[14], 24);
    CHECK_EQ(v5[16], 3);  // BI_BITFIELDS

    // a top-down 8-bit palette image with 2 colours, rows padded
    Bytes p(40 + 8 + 2 * 4, 0);
    le32(&p, 0, 40);
    le32(&p, 4, 3);                       // width
    le32(&p, 8, static_cast<uint32_t>(-2));  // top-down
    p[12] = 1;
    p[14] = 8;
    le32(&p, 32, 2);                // 2 colours
    le32(&p, 40, 0x00FF0000);       // red
    le32(&p, 44, 0x000000FF);       // blue
    p[48] = 0, p[49] = 1, p[50] = 1;  // row 0: red blue blue
    p[52] = 1, p[53] = 0, p[54] = 2;  // row 1: blue red (index 2: beyond the palette: black)
    const auto pd = clip_dib_decode(p.data(), p.size());
    CHECK(pd && pd->width == 3 && pd->height == 2);
    if (pd) {
        CHECK(pd->rgba[0] == 255 && pd->rgba[1] == 0 && pd->rgba[2] == 0 && pd->rgba[3] == 255);
        CHECK(pd->rgba[4] == 0 && pd->rgba[6] == 255);
        CHECK(pd->rgba[12] == 0 && pd->rgba[14] == 255);  // row 1 starts blue
        CHECK(pd->rgba[20] == 0 && pd->rgba[21] == 0 && pd->rgba[22] == 0);
    }
    // 1 bit, bottom-up, 9 pixels wide (two bytes a row, padded to 4)
    Bytes m(40 + 8 + 4, 0);
    le32(&m, 0, 40);
    le32(&m, 4, 9);
    le32(&m, 8, 1);
    m[12] = 1;
    m[14] = 1;
    le32(&m, 44, 0x00FFFFFF);  // colour 1 white
    m[48] = 0x80;              // first pixel white
    m[49] = 0x80;              // ninth white
    const auto md = clip_dib_decode(m.data(), m.size());
    CHECK(md && md->rgba[0] == 255 && md->rgba[4] == 0 && md->rgba[32] == 255);
    // 16 bits 5-6-5 by BI_BITFIELDS after a 40-byte header
    Bytes s(40 + 12 + 4, 0);
    le32(&s, 0, 40);
    le32(&s, 4, 2);
    le32(&s, 8, 1);
    s[12] = 1;
    s[14] = 16;
    le32(&s, 16, 3);
    le32(&s, 40, 0xF800);
    le32(&s, 44, 0x07E0);
    le32(&s, 48, 0x001F);
    s[52] = 0x00, s[53] = 0xF8;  // pure red
    s[54] = 0xE0, s[55] = 0x07;  // pure green
    const auto sd = clip_dib_decode(s.data(), s.size());
    CHECK(sd && sd->rgba[0] == 255 && sd->rgba[1] == 0 && sd->rgba[5] == 255 && sd->rgba[4] == 0);
    // 32 bits BI_RGB, plain header: alpha not used
    Bytes q(40 + 4, 0);
    le32(&q, 0, 40);
    le32(&q, 4, 1);
    le32(&q, 8, 1);
    q[12] = 1;
    q[14] = 32;
    q[40] = 1, q[41] = 2, q[42] = 3, q[43] = 0;
    const auto qd = clip_dib_decode(q.data(), q.size());
    CHECK(qd && qd->rgba == b({3, 2, 1, 255}));
    // V5 with an alpha mask of zeros everywhere: opaque
    ClipImage clear = test_image(2, 2);
    for (size_t i = 3; i < clear.rgba.size(); i += 4)
        clear.rgba[i] = 0;
    const Bytes cv = clip_dibv5_encode(clear);
    const auto cd = clip_dib_decode(cv.data(), cv.size());
    CHECK(cd && cd->rgba[3] == 255 && cd->rgba[15] == 255);

    // refused: short, bad header size, planes, bpp, compression, masks
    // with holes, data short by a byte, sizes over the limits, INT32_MIN
    CHECK(!clip_dib_decode(dib.data(), 39));
    CHECK(!clip_dib_decode(dib.data(), dib.size() - 1));
    CHECK(!clip_dib_decode(nullptr, 0));
    const auto bad = [&](size_t at, uint32_t v, const Bytes& base) {
        Bytes x = base;
        le32(&x, at, v);
        return !clip_dib_decode(x.data(), x.size());
    };
    CHECK(bad(0, 64, dib));
    CHECK(bad(0, 100000, dib));
    CHECK(bad(4, 0, dib));
    CHECK(bad(4, static_cast<uint32_t>(-5), dib));
    CHECK(bad(8, 0, dib));
    CHECK(bad(8, 0x80000000u, dib));
    CHECK(bad(4, 40000, dib));                // wider than allowed
    CHECK(bad(4, 20000, dib) && bad(8, 20000, dib));
    CHECK(bad(12, 2 | (24 << 16), dib));       // planes 2
    CHECK(bad(12, 1 | (12 << 16), dib));       // 12 bits
    CHECK(bad(16, 1, dib));                    // RLE8
    CHECK(bad(16, 3, dib));                    // bitfields with 24 bits
    CHECK(bad(32, 3, p));                      // more colours than the data has
    CHECK(bad(32, 300, p));                    // more than 8 bits allow
    CHECK(bad(40, 0xF0F0, s));                 // a mask with holes
    CHECK(bad(32, 1000, dib));                 // an optional table beyond limits
    Bytes s_short(s.begin(), s.begin() + 50);  // masks cut off
    CHECK(!clip_dib_decode(s_short.data(), s_short.size()));

    // encoders refuse what is inconsistent
    ClipImage wrong = test_image(2, 2);
    wrong.rgba.pop_back();
    CHECK(clip_dib_encode(wrong).empty() && clip_dibv5_encode(wrong).empty() && clip_png_encode(wrong).empty());
    CHECK(clip_dib_encode(ClipImage{}).empty());
}

void test_png()
{
    const ClipImage img = test_image(7, 4);
    const Bytes png = clip_png_encode(img);
    CHECK(png.size() > 8 && png[0] == 0x89 && png[1] == 'P');
    const auto d = clip_image_file_decode(png.data(), png.size());
    CHECK(d && d->width == 7 && d->height == 4 && d->rgba == img.rgba);
    // a BMP file: the DIB behind a 14-byte file header
    const Bytes dib = clip_dibv5_encode(img);
    Bytes bmp = b({'B', 'M'});
    bmp.resize(14, 0);
    le32(&bmp, 2, static_cast<uint32_t>(14 + dib.size()));
    le32(&bmp, 10, 14 + 124);
    bmp.insert(bmp.end(), dib.begin(), dib.end());
    const auto bd = clip_image_file_decode(bmp.data(), bmp.size());
    CHECK(bd && bd->width == 7 && bd->height == 4);
    // garbage, truncation, nothing
    CHECK(!clip_image_file_decode(png.data(), 20));
    CHECK(!clip_image_file_decode(png.data(), 0));
    CHECK(!clip_image_file_decode(nullptr, 5));
    const Bytes junk(100, 0xAB);
    CHECK(!clip_image_file_decode(junk.data(), junk.size()));
    // a PNG header claiming 100000 x 1: refused before decoding
    Bytes big = png;
    big[16] = 0, big[17] = 1, big[18] = 0x86, big[19] = 0xA0;  // width 100000
    CHECK(!clip_image_file_decode(big.data(), big.size()));
}

void test_safe_paths()
{
    CHECK(clip_safe_relative_path("a.txt") == std::optional<std::string>("a.txt"));
    CHECK(clip_safe_relative_path("dir\\sub\\f") == std::optional<std::string>("dir/sub/f"));
    CHECK(clip_safe_relative_path("dir/x y.z") == std::optional<std::string>("dir/x y.z"));
    CHECK(clip_safe_relative_path("...") == std::optional<std::string>("..."));
    CHECK(clip_safe_relative_path("\xC3\xA9t\xC3\xA9") == std::optional<std::string>("\xC3\xA9t\xC3\xA9"));
    for (const char* bad : {"", "..", ".", "a\\..\\b", "../x", "/etc/passwd", "\\x", "C:\\x", "C:x", "a\\\\b", "a\\",
                            "a/./b", "a\tb", "a\x7F", "x:y", "\xFF"})
        CHECK(!clip_safe_relative_path(bad));
    CHECK(!clip_safe_relative_path(std::string_view("a\0b", 3)));
    CHECK(!clip_safe_relative_path(std::string(256, 'a')));
    CHECK(clip_safe_relative_path(std::string(255, 'a')));
    std::string deep;
    for (int i = 0; i < 1000; i++)
        deep += "abcd/";
    deep += "e";
    CHECK(!clip_safe_relative_path(deep));  // over 4096
}

void test_file_group()
{
    std::vector<ClipFile> files(3);
    files[0].path = "dir";
    files[0].directory = true;
    files[0].write_time = clip_unix_to_filetime(1700000000);
    files[1].path = "dir/\xC3\xA9.txt";
    files[1].size = 0x123456789ULL;
    files[1].has_size = true;
    files[2].path = "top.bin";
    files[2].size = 7;
    files[2].has_size = true;
    const auto enc = clip_file_group_encode(files);
    CHECK(enc && enc->size() == 4 + 3 * 592);
    if (!enc)
        return;
    // the wire form: count, flags, directory attribute, size halves, name
    CHECK_EQ((*enc)[0], 3);
    CHECK_EQ((*enc)[4 + 36], 0x10);
    CHECK_EQ((*enc)[4 + 592 + 64], 0x01);  // size high word
    CHECK_EQ((*enc)[4 + 592 + 68], 0x89);
    CHECK_EQ((*enc)[4 + 592 + 72], 'd');
    CHECK_EQ((*enc)[4 + 592 + 72 + 6], '\\');
    const auto dec = clip_file_group_decode(enc->data(), enc->size());
    CHECK(dec && dec->size() == 3);
    if (dec && dec->size() == 3) {
        CHECK((*dec)[0].path == "dir" && (*dec)[0].directory && !(*dec)[0].has_size);
        CHECK_EQ(clip_filetime_to_unix((*dec)[0].write_time), 1700000000);
        CHECK((*dec)[1].path == "dir/\xC3\xA9.txt" && !(*dec)[1].directory && (*dec)[1].size == 0x123456789ULL);
        CHECK((*dec)[2].path == "top.bin" && (*dec)[2].size == 7 && (*dec)[2].has_size);
    }
    // refused: a count beyond the data, beyond the limit, a name without
    // NUL, an unsafe name, short data
    Bytes x = *enc;
    le32(&x, 0, 4);
    CHECK(!clip_file_group_decode(x.data(), x.size()));
    le32(&x, 0, 0xFFFFFFFF);
    CHECK(!clip_file_group_decode(x.data(), x.size()));
    x = *enc;
    for (size_t i = 0; i < 520; i++)
        x[4 + 72 + i] = 'a';
    CHECK(!clip_file_group_decode(x.data(), x.size()));
    x = *enc;
    x[4 + 72] = '.', x[4 + 74] = '.', x[4 + 76] = 0;  // ".."
    CHECK(!clip_file_group_decode(x.data(), x.size()));
    x = *enc;
    x[4 + 72] = '\\';  // rooted
    CHECK(!clip_file_group_decode(x.data(), x.size()));
    CHECK(!clip_file_group_decode(enc->data(), 3));
    CHECK(!clip_file_group_decode(enc->data(), enc->size() - 1));
    const Bytes empty = b({0, 0, 0, 0});
    const auto none = clip_file_group_decode(empty.data(), empty.size());
    CHECK(none && none->empty());
    // encoding refuses unsafe or too long names
    std::vector<ClipFile> bad(1);
    bad[0].path = "../x";
    CHECK(!clip_file_group_encode(bad));
    bad[0].path = std::string(200, 'a') + "/" + std::string(100, 'b');
    CHECK(!clip_file_group_encode(bad));  // 301 UTF-16 units
    // FILETIME edges
    CHECK_EQ(clip_unix_to_filetime(0), 116444736000000000ULL);
    CHECK_EQ(clip_unix_to_filetime(-20000000000LL), 0u);
    CHECK_EQ(clip_filetime_to_unix(116444736000000000ULL), 0);
}

void test_uri_lists()
{
    const std::vector<std::string> paths = {"/home/u/a b.txt", "/tmp/\xC3\xA9%#?"};
    const std::string list = clip_uri_list(paths);
    CHECK(list == "file:///home/u/a%20b.txt\r\nfile:///tmp/%C3%A9%25%23%3F\r\n");
    CHECK(clip_parse_uri_list(list) == paths);
    const std::string gnome = clip_gnome_copied_files(paths);
    CHECK(gnome.rfind("copy\nfile:///home/u/a%20b.txt\n", 0) == 0);
    CHECK(clip_parse_uri_list(gnome) == paths);
    // comments, other hosts and schemes, bad escapes, %00, localhost, no
    // trailing newline, a NUL at the end
    const std::string mixed = "# comment\r\nhttp://x/y\r\nfile://otherhost/z\r\nfile:///bad%zz\r\nfile:///nul%00\r\n"
                              "file://localhost/ok\r\nfile:///last";
    CHECK(clip_parse_uri_list(mixed) == (std::vector<std::string>{"/ok", "/last"}));
    CHECK(clip_parse_uri_list(std::string_view("file:///z\0", 10)) == std::vector<std::string>{"/z"});
    CHECK(clip_parse_uri_list("file:///cut%4").empty());
    // a raw NUL inside (found by fuzz_clip_formats)
    CHECK(clip_parse_uri_list(std::string_view("file:///a\0b\nfile:///c", 21)) == std::vector<std::string>{"/c"});
    CHECK(clip_parse_uri_list("file://").empty());
    CHECK(clip_parse_uri_list("").empty());
}

}  // namespace

int main()
{
    test_text();
    test_html();
    test_dib();
    test_png();
    test_safe_paths();
    test_file_group();
    test_uri_lists();
    return test::result();
}
