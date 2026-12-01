// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "proto/buffer.h"

using namespace urdpc;

static void test_reader_bounds()
{
    const uint8_t d[] = {1, 2, 3};
    Reader r(d, 3);
    CHECK_EQ(r.u16le(), 0x0201);
    CHECK(r.ok());
    CHECK_EQ(r.u16le(), 0);  // past the end: zero, failed
    CHECK(!r.ok());
    CHECK_EQ(r.u8(), 0);     // stays failed
    CHECK_EQ(r.remaining(), 0u);
}

static void test_reader_endianness()
{
    const uint8_t d[] = {0x12, 0x34, 0x56, 0x78, 0x12, 0x34, 0x56, 0x78};
    Reader r(d, sizeof(d));
    CHECK_EQ(r.u32be(), 0x12345678u);
    CHECK_EQ(r.u32le(), 0x78563412u);
    CHECK(r.ok() && r.empty());
}

static void test_sub_reader()
{
    const uint8_t d[] = {1, 2, 3, 4};
    Reader r(d, 4);
    Reader s = r.sub(2);
    CHECK_EQ(s.u16be(), 0x0102);
    CHECK(s.ok() && s.empty());
    Reader bad = r.sub(3);
    CHECK(!bad.ok());
    CHECK(!r.ok());
}

static void test_utf16()
{
    Writer w;
    w.utf16("aé€😀", true);
    // a, é (00e9), € (20ac), U+1F600 as d83d de00, terminator
    CHECK_BYTES(w.data(), test::from_hex("6100 e900 ac20 3dd8 00de 0000"));
    Writer f;
    f.utf16_fixed("abcdef", 4);  // truncated to 3 + terminator
    CHECK_BYTES(f.data(), test::from_hex("6100 6200 6300 0000"));
    // invalid UTF-8 becomes U+FFFD per byte
    CHECK(utf8_to_utf16(std::string("\xff\xc3", 2)) == std::u16string(u"\xFFFD\xFFFD"));
    // overlong encoding of '/' is rejected
    CHECK(utf8_to_utf16(std::string("\xc0\xaf", 2)) == std::u16string(u"\xFFFD\xFFFD"));
}


static std::u16string u(const char* hex) { return utf8_to_utf16(std::string(reinterpret_cast<const char*>(test::from_hex(hex).data()), test::from_hex(hex).size())); }

// Boundaries of every UTF-8 sequence length, overlongs, surrogates, range.
static void test_utf8_boundaries()
{
    const std::u16string R(1, u'\xFFFD');
    CHECK(u("7f") == u"\x7F");
    CHECK(u("c280") == u"\x80");
    CHECK(u("c1bf") == R + R);              // overlong 0x7F
    CHECK(u("dfbf") == u"\x7FF");
    CHECK(u("e0a080") == u"\x800");
    CHECK(u("e09fbf") == R + R + R);        // overlong 0x7FF
    CHECK(u("e18080") == u"\x1000");
    CHECK(u("ed9fbf") == u"\xD7FF");
    CHECK(u("eda080") == R + R + R);        // U+D800
    CHECK(u("edbfbf") == R + R + R);        // U+DFFF
    CHECK(u("ee8080") == u"\xE000");
    CHECK(u("efbfbf") == u"\xFFFF");
    CHECK(u("f0908080") == u"\xD800\xDC00");  // U+10000
    CHECK(u("f08fbfbf") == R + R + R + R);  // overlong 0xFFFF
    CHECK(u("f1808080") == u"\xD8C0\xDC00");  // U+40000
    CHECK(u("f48fbfbf") == u"\xDBFF\xDFFF");  // U+10FFFF
    CHECK(u("f4908080") == R + R + R + R);  // U+110000
    CHECK(u("f8808080") == R + R + R + R);  // no 5-byte forms
    CHECK(u("8041") == R + u"A");           // lone continuation byte
    CHECK(u("e282") == R + R);              // truncated at the end
    CHECK(u("e24141") == R + u"AA");        // bad continuation
    CHECK(u("") == u"");
}

static void test_utf16_fixed_sizes()
{
    for (size_t chars : {0u, 1u, 3u, 4u, 5u}) {
        Writer w;
        w.utf16_fixed("abc", chars);
        const Bytes want[] = {{}, test::from_hex("0000"), test::from_hex("6100 6200 0000"),
                              test::from_hex("6100 6200 6300 0000"), test::from_hex("6100 6200 6300 0000 0000")};
        CHECK_BYTES(w.data(), want[chars == 0 ? 0 : chars == 1 ? 1 : chars - 1]);
    }
}

int main()
{
    test_reader_bounds();
    test_reader_endianness();
    test_sub_reader();
    test_utf16();
    test_utf8_boundaries();
    test_utf16_fixed_sizes();
    return test::result();
}
