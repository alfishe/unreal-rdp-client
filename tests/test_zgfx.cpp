// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "check.h"
#include "proto/zgfx.h"

using namespace urdpc;

static Bytes text(size_t n)
{
    static const char* words[] = {"surface ", "frame ", "pixel ", "codec ", "\x00\x01\xff", "AVC420 "};
    std::string s;
    uint32_t x = 7;
    while (s.size() < n) {
        x = x * 1103515245 + 12345;
        s += words[(x >> 16) % 6];
    }
    s.resize(n);
    return Bytes(s.begin(), s.end());
}

static void roundtrip(ByteView data, bool compress)
{
    ZgfxEncoder enc(compress);
    ZgfxDecoder dec;
    const Bytes c = enc.compress(data);
    Bytes out;
    CHECK(dec.decompress(c, &out));
    CHECK(out.size() == data.size() && std::equal(out.begin(), out.end(), data.begin()));
}

static void test_roundtrips()
{
    roundtrip({}, true);
    roundtrip(Bytes{0x42}, true);
    roundtrip(text(1000), true);
    roundtrip(test::random_bytes(3000, 9), true);
    roundtrip(Bytes(100000, 0), true);  // long matches, multipart
    roundtrip(text(200000), true);
    roundtrip(text(200000), false);
    // every byte value, including those with short literal codes
    Bytes all(256);
    for (int i = 0; i < 256; i++)
        all[i] = static_cast<uint8_t>(i);
    roundtrip(all, true);
}

static void test_history_across_messages()
{
    ZgfxEncoder enc;
    ZgfxDecoder dec;
    // random data: the only matches are into the previous message
    const Bytes a = test::random_bytes(5000, 11);
    Bytes out;
    CHECK(dec.decompress(enc.compress(a), &out));
    const Bytes c = enc.compress(a);  // repeats: matches into the previous message
    CHECK(c.size() < 100);
    CHECK(dec.decompress(c, &out) && out == a);
    // a fresh decoder cannot resolve those matches
    ZgfxDecoder fresh;
    CHECK(!fresh.decompress(c, &out));
}

static void test_compression_ratio()
{
    ZgfxEncoder enc;
    const Bytes data = text(60000);
    CHECK(enc.compress(data).size() < data.size() / 3);
}

static void test_malformed()
{
    ZgfxDecoder d;
    Bytes out;
    CHECK(!d.decompress({}, &out));
    CHECK(!d.decompress(test::from_hex("e0"), &out));            // no segment header
    CHECK(!d.decompress(test::from_hex("e0 05 00"), &out));      // wrong compression type
    CHECK(!d.decompress(test::from_hex("e0 24 08"), &out));      // padding > 7
    CHECK(!d.decompress(test::from_hex("e0 24 88 00"), &out));   // match before any history
    CHECK(!d.decompress(test::from_hex("e1 0100 05000000 02000000 0441"), &out));  // size mismatch
    CHECK(!d.decompress(test::from_hex("e2"), &out));            // unknown descriptor
    // raw segment
    CHECK(d.decompress(test::from_hex("e0 04 414243"), &out) && out == (Bytes{'A', 'B', 'C'}));
    // output limit
    ZgfxDecoder small(4);
    CHECK(!small.decompress(test::from_hex("e0 04 4142434445"), &out));
}

static void test_unencoded_run()
{
    // literal 'A', then an unencoded run of 2 bytes "BC":
    // 0 01000001 | 10001 00000 | 000000000000010 | align | 'B' 'C'
    // (the count has 15 bits: Windows sends such runs; with 16 they misparse)
    Bytes seg = {0x24};
    // bits: 0 0100 0001 1000 1000 0000 0000 0000 0000 10 -> pad to byte
    // assemble with a small bit writer
    std::vector<int> bits;
    auto put = [&](uint32_t v, int n) {
        for (int i = n - 1; i >= 0; i--)
            bits.push_back((v >> i) & 1);
    };
    put(0, 1);
    put('A', 8);
    put(17, 5);
    put(0, 5);
    put(2, 15);
    while (bits.size() % 8)
        bits.push_back(0);
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int k = 0; k < 8; k++)
            b = static_cast<uint8_t>(b << 1 | bits[i + k]);
        seg.push_back(b);
    }
    seg.push_back('B');
    seg.push_back('C');
    seg.push_back(0);  // no padding bits after the raw bytes
    Bytes msg = {0xE0};
    msg.insert(msg.end(), seg.begin(), seg.end());
    ZgfxDecoder d;
    Bytes out;
    CHECK(d.decompress(msg, &out));
    CHECK(out == (Bytes{'A', 'B', 'C'}));
}


// Bit string builder for hand-made segments: "0101" style strings.
struct Bits
{
    std::string s;
    Bits& add(const char* b)
    {
        s += b;
        return *this;
    }
    Bits& num(uint32_t v, int n)
    {
        for (int i = n - 1; i >= 0; i--)
            s += ((v >> i) & 1) ? '1' : '0';
        return *this;
    }
    // compressed RDP8 segment inside a single-segment message
    Bytes message() const
    {
        Bytes m = {0xE0, 0x24};
        uint8_t acc = 0;
        int n = 0;
        for (char c : s) {
            acc = static_cast<uint8_t>(acc << 1 | (c == '1'));
            if (++n == 8) {
                m.push_back(acc);
                acc = 0;
                n = 0;
            }
        }
        const uint8_t pad = static_cast<uint8_t>(n ? 8 - n : 0);
        if (n)
            m.push_back(static_cast<uint8_t>(acc << pad));
        m.push_back(pad);
        return m;
    }
};

// [MS-RDPEGFX] 4.x example, as used by FreeRDP's codec test: three segments,
// the last one compressed.
static void test_spec_fox_multipart()
{
    const Bytes msg = test::from_hex(
        "E1 03 00 2B 00 00 00 11 00 00 00 04 54 68 65 20 71 75 69 63 6B 20 62 72 6F 77 6E 20 0E 00 00 00"
        "04 66 6F 78 20 6A 75 6D 70 73 20 6F 76 65 10 00 00 00 24 39 08 0E 91 F8 D8 61 3D 1E 44 06 43 79"
        "9C 02");
    ZgfxDecoder d;
    Bytes out;
    CHECK(d.decompress(msg, &out));
    const std::string want = "The quick brown fox jumps over the lazy dog";
    CHECK(std::string(out.begin(), out.end()) == want);
    // the single-segment form
    Bytes single = {0xE0, 0x04};
    single.insert(single.end(), want.begin(), want.end());
    ZgfxDecoder d2;
    CHECK(d2.decompress(single, &out) && std::string(out.begin(), out.end()) == want);
}

// Every literal token, typed from the specification table as bit strings.
static void test_literal_tokens()
{
    const std::pair<const char*, uint8_t> lits[] = {
        {"11000", 0x00},    {"11001", 0x01},    {"110100", 0x02},   {"110101", 0x03},   {"110110", 0xFF},
        {"1101110", 0x04},  {"1101111", 0x05},  {"1110000", 0x06},  {"1110001", 0x07},  {"1110010", 0x08},
        {"1110011", 0x09},  {"1110100", 0x0A},  {"1110101", 0x0B},  {"1110110", 0x3A},  {"1110111", 0x3B},
        {"1111000", 0x3C},  {"1111001", 0x3D},  {"1111010", 0x3E},  {"1111011", 0x3F},  {"1111100", 0x40},
        {"1111101", 0x80},  {"11111100", 0x0C}, {"11111101", 0x38}, {"11111110", 0x39}, {"11111111", 0x66},
    };
    for (const auto& [bits, byte] : lits) {
        ZgfxDecoder d;
        Bytes out;
        // the token, then a plain literal 'z' to check the bit position after it
        const Bytes m = Bits{}.add(bits).add("0").num('z', 8).message();
        CHECK(d.decompress(m, &out));
        CHECK(out.size() == 2 && out[0] == byte && out[1] == 'z');
        if (!(out.size() == 2 && out[0] == byte))
            std::printf("  literal %s -> want %02x\n", bits, byte);
    }
    // plain literal: 0 + 8 bits, for every value
    for (int v = 0; v < 256; v++) {
        ZgfxDecoder d;
        Bytes out;
        CHECK(d.decompress(Bits{}.add("0").num(static_cast<uint32_t>(v), 8).message(), &out) && out.size() == 1 &&
              out[0] == v);
    }
    // the encoder uses the short codes too
    ZgfxEncoder enc;
    const Bytes c = enc.compress(Bytes{0x00, 0xFF, 0x66});
    // 5 + 6 + 8 = 19 bits = 3 bytes, plus descriptor, header and padding byte;
    // plain 9-bit literals would need 4 bytes
    CHECK_EQ(c.size(), 6u);
}

static uint8_t pattern(size_t i)
{
    return static_cast<uint8_t>((i * 2654435761u) >> 13);
}

// Match distance ranges at both ends, against a history of known content.
static void test_match_distances()
{
    struct Range
    {
        const char* prefix;
        int bits;
        uint32_t base;
    };
    const Range ranges[] = {
        {"10001", 5, 0},          {"10010", 7, 32},         {"10011", 9, 160},       {"10100", 10, 672},
        {"10101", 12, 1696},      {"101100", 14, 5792},     {"101101", 15, 22176},   {"1011100", 18, 54944},
        {"1011101", 20, 317088},  {"10111100", 20, 1365664}, {"10111101", 21, 2414240},
        {"101111100", 22, 4511392}, {"101111101", 23, 8705696}, {"101111110", 24, 17094304},
    };
    // fill the whole history with a raw multipart message
    const size_t hist = ZgfxDecoder::kHistorySize;
    Bytes fill(hist);
    for (size_t i = 0; i < hist; i++)
        fill[i] = pattern(i);
    Writer w;
    const size_t seg = 65535;
    const size_t nseg = (hist + seg - 1) / seg;
    w.u8(0xE1);
    w.u16le(static_cast<uint16_t>(nseg));
    w.u32le(static_cast<uint32_t>(hist));
    for (size_t off = 0; off < hist; off += seg) {
        const size_t n = std::min(seg, hist - off);
        w.u32le(static_cast<uint32_t>(n + 1));
        w.u8(0x04);
        w.bytes(ByteView(fill.data() + off, n));
    }
    const Bytes prime = w.take();

    for (const auto& r : ranges) {
        for (uint32_t v : {0u, (1u << r.bits) - 1}) {
            const uint64_t dist = uint64_t{r.base} + v;
            ZgfxDecoder d;
            Bytes out;
            CHECK(d.decompress(prime, &out));
            // match: prefix, distance bits, length 3 ("0")
            const Bytes m = Bits{}.add(r.prefix).num(v, r.bits).add("0").message();
            const bool ok = d.decompress(m, &out);
            if (dist == 0 || dist > hist) {
                // distance 0 is an unencoded run (needs more bits), beyond history is an error
                if (dist > hist)
                    CHECK(!ok);
                continue;
            }
            CHECK(ok && out.size() == 3);
            if (ok && out.size() == 3) {
                const size_t src = hist - static_cast<size_t>(dist);
                bool same = true;
                for (size_t k = 0; k < 3; k++)
                    same = same && out[k] == pattern(src + k);
                CHECK(same);
                if (!same)
                    std::printf("  distance %llu via %s wrong\n", static_cast<unsigned long long>(dist), r.prefix);
            }
        }
    }
}

// Match lengths: 0 -> 3, 10xx -> 4..7, 110xxx -> 8..15, ...
static void test_match_lengths()
{
    struct L
    {
        const char* code;
        uint32_t extra;
        int extra_bits;
        uint32_t len;
    };
    const L lens[] = {
        {"0", 0, 0, 3},        {"10", 0, 2, 4},        {"10", 3, 2, 7},         {"110", 0, 3, 8},
        {"110", 7, 3, 15},     {"1110", 0, 4, 16},     {"1110", 15, 4, 31},     {"11110", 0, 5, 32},
        {"111111111111110", 0, 15, 65536 / 2 * 1},  // 2^15 .. 2^16-1
        {"111111111111110", 0x7FFF, 15, 65535},
    };
    for (const auto& l : lens) {
        ZgfxDecoder d;
        Bytes out;
        // literal 'a', then a match at distance 1 repeats it len times
        Bits b;
        b.add("0").num('a', 8).add("10001").num(1, 5).add(l.code);
        if (l.extra_bits)
            b.num(l.extra, l.extra_bits);
        CHECK(d.decompress(b.message(), &out));
        CHECK_EQ(out.size(), 1 + l.len);
        CHECK(std::all_of(out.begin(), out.end(), [](uint8_t c) { return c == 'a'; }));
    }
    // a length code that never ends is refused
    ZgfxDecoder d;
    Bytes out;
    CHECK(!d.decompress(Bits{}.add("0").num('a', 8).add("10001").num(1, 5).add("1111111111111111111111111").message(),
                        &out));
}

// Padding: the trailing byte says how many bits of the last byte are unused.
static void test_padding()
{
    ZgfxDecoder d;
    Bytes out;
    // literal 'A' = 9 bits: 7 bits of padding
    CHECK(d.decompress(test::from_hex("e0 24 20 80 07"), &out) && out == (Bytes{'A'}));
    // claiming 6 padding bits leaves one extra bit, which is not a complete token
    CHECK(!d.decompress(test::from_hex("e0 24 20 80 06"), &out));
    // a padding byte of 0 with an exact fit: two literals 'A' 'B' = 18 bits -> no
    Bytes two = Bits{}.add("0").num('A', 8).add("0").num('B', 8).message();
    CHECK(d.decompress(two, &out) && out == (Bytes{'A', 'B'}));
}


// Every way a compressed segment can end early or break a limit.
static void test_decoder_errors()
{
    Bytes out;
    auto fails = [&](const Bytes& m, size_t max = 64 * 1024 * 1024) {
        ZgfxDecoder d(max);
        return !d.decompress(m, &out);
    };
    const char* A = "001000001";  // literal 'A'
    CHECK(fails(Bits{}.add(A).add("111").message()));        // prefix cut short
    CHECK(fails(Bits{}.add(A).add("111111111").message()));  // no such prefix
    CHECK(fails(Bits{}.add(A).add("00100").message()));      // literal value cut short
    CHECK(fails(Bits{}.add(A).add("10001").num(0, 5).num(5, 10).message()));                 // run count cut
    CHECK(fails(Bits{}.add(A).add("10001").num(0, 5).num(3, 15).message()));                 // run data missing
    CHECK(fails(Bits{}.add(A).add("10001").num(1, 5).message()));                            // length bit missing
    CHECK(fails(Bits{}.add(A).add("10001").num(1, 5).add("1").message()));                   // length code cut
    CHECK(fails(Bits{}.add(A).add("10001").num(1, 5).add("10").num(1, 1).message()));        // extra bits cut
    CHECK(fails(Bits{}.add(A).add("10001").num(1, 3).message()));                            // distance cut
    CHECK(fails(test::from_hex("e0 24")));        // compressed, no padding byte
    CHECK(fails(test::from_hex("e0 24 01")));     // padding beyond the data
    CHECK(fails(test::from_hex("e0 24 20 80 08")));
    CHECK(fails(test::from_hex("e1 0100")));      // multipart header cut
    CHECK(fails(test::from_hex("e1 0100 03000000 02000000 0441")));  // segment cut
    CHECK(fails(test::from_hex("e1 0200 02000000 02000000 0441 01000000 05")));  // bad second segment
    // output limits are inclusive
    CHECK(!fails(Bits{}.add(A).add(A).message(), 2));
    CHECK(fails(Bits{}.add(A).add(A).message(), 1));
    CHECK(!fails(test::from_hex("e0 04 414243"), 3));
    CHECK(fails(test::from_hex("e0 04 414243"), 2));
    CHECK(!fails(Bits{}.add(A).add("10001").num(1, 5).add("0").message(), 4));
    CHECK(fails(Bits{}.add(A).add("10001").num(1, 5).add("0").message(), 3));
    {
        Bits b;
        b.add(A).add("10001").num(0, 5).num(2, 15);
        while (b.s.size() % 8)
            b.s += '0';
        b.num('B', 8).num('C', 8);
        CHECK(!fails(b.message(), 3));
        CHECK(fails(b.message(), 2));
    }
    CHECK(!fails(test::from_hex("e1 0100 02000000 03000000 044142"), 2));
    CHECK(fails(test::from_hex("e1 0100 02000000 03000000 044142"), 1));
}

// An unencoded run enters the history.
static void test_run_in_history()
{
    Bits b;
    b.add("10001").num(0, 5).num(3, 15);
    while (b.s.size() % 8)
        b.s += '0';
    b.num('x', 8).num('y', 8).num('z', 8);
    // the run is aligned raw data: the bit string continues after it
    b.add("10001").num(3, 5).add("0");
    ZgfxDecoder d;
    Bytes out;
    CHECK(d.decompress(b.message(), &out) && out == (Bytes{'x', 'y', 'z', 'x', 'y', 'z'}));
}

// Lengths with 16 extra bits are the longest allowed.
static void test_longest_length()
{
    ZgfxDecoder d;
    Bytes out;
    Bits b;
    b.add("0").num('a', 8).add("10001").num(1, 5).add("1111111111111110").num(5, 16);
    CHECK(d.decompress(b.message(), &out) && out.size() == 1 + 65536 + 5);
    Bits c;
    c.add("0").num('a', 8).add("10001").num(1, 5).add("11111111111111110").num(0, 17);
    CHECK(!d.decompress(c.message(), &out));
}

// The history is a ring of kHistorySize bytes: matches across the wrap, and
// no distance beyond it.
static void test_history_wrap()
{
    const size_t H = ZgfxDecoder::kHistorySize;
    ZgfxDecoder d;
    Bytes out;
    auto raw = [&](size_t n, uint8_t v) {
        Bytes m = {0xE0, 0x04};
        m.resize(2 + n, v);
        return d.decompress(m, &out);
    };
    CHECK(raw(H - 2, 0x11));
    CHECK(d.decompress(test::from_hex("e0 04 5657585960"), &out));  // crosses the end of the ring
    // distance 5, length 5: copies across the wrap
    CHECK(d.decompress(Bits{}.add("10001").num(5, 5).add("10").num(1, 2).message(), &out));
    CHECK(out == test::from_hex("5657585960"));
    // the oldest byte still in the history
    Bits far;
    far.add("10111101").num(static_cast<uint32_t>(H - 2414240), 21).add("0");
    CHECK(d.decompress(far.message(), &out) && out == test::from_hex("111111"));
    // one beyond
    Bits too;
    too.add("10111101").num(static_cast<uint32_t>(H + 1 - 2414240), 21).add("0");
    CHECK(raw(H, 0x22));  // the history is full and stays at its size
    CHECK(!d.decompress(too.message(), &out));
}

// A raw segment longer than the history: its last kHistorySize bytes stay,
// the newest at distance 1, the oldest at kHistorySize.
static void test_raw_longer_than_history()
{
    const size_t H = ZgfxDecoder::kHistorySize;
    ZgfxDecoder d(H + 16);
    Bytes m = {0xE0, 0x04};
    for (size_t i = 0; i < H + 5; i++)
        m.push_back(static_cast<uint8_t>(i % 251));
    Bytes out;
    CHECK(d.decompress(m, &out) && out.size() == H + 5);
    // distance 1, length 3: the last byte thrice
    CHECK(d.decompress(Bits{}.add("10001").num(1, 5).add("0").message(), &out));
    const uint8_t last = static_cast<uint8_t>((H + 4) % 251);
    CHECK(out == Bytes({last, last, last}));
    // distance H (the oldest byte still there: written 5th; the 3 just copied shifted it by 3)
    ZgfxDecoder e(H + 16);
    CHECK(e.decompress(m, &out));
    Bits far;
    far.add("10111101").num(static_cast<uint32_t>(H - 2414240), 21).add("0");
    CHECK(e.decompress(far.message(), &out) && out == Bytes({5 % 251, 6, 7}));
}

static uint64_t fnv(ByteView b, uint64_t h = 1469598103934665603ull)
{
    for (uint8_t c : b)
        h = (h ^ c) * 1099511628211ull;
    return h;
}


static void test_decoder_bit_edges()
{
    Bytes out;
    // padding of 8 is refused even when the bits before it would decode
    {
        ZgfxDecoder d;
        Bits b;
        b.add("11000").add("11000").add("110100");  // 00 00 02, exactly 16 bits
        Bytes m = b.message();                      // pad 0
        CHECK(d.decompress(m, &out) && out == test::from_hex("000002"));
        m.back() = 8;
        m.insert(m.end() - 1, 0x00);
        CHECK(!d.decompress(m, &out));
    }
    // a 9-bit code with no token
    {
        ZgfxDecoder d;
        CHECK(!d.decompress(Bits{}.add("0").num('A', 8).add("101111111").message(), &out));
    }
    // a run whose count ends on a byte boundary: the data follows directly
    {
        ZgfxDecoder d;
        Bits b;
        b.add("0").num('A', 8).add("110100").add("10001").num(0, 5).num(2, 15);  // 40 bits
        CHECK(b.s.size() == 40);
        b.num('x', 8).num('y', 8);
        CHECK(d.decompress(b.message(), &out) && out == (Bytes{'A', 2, 'x', 'y'}));
    }
    // an empty run at the very end
    {
        ZgfxDecoder d;
        Bits b;
        b.add("0").num('A', 8).add("110100").add("10001").num(0, 5).num(0, 15);  // 40 bits
        CHECK(d.decompress(b.message(), &out) && out == (Bytes{'A', 2}));
    }
}

// What the encoder finds, beyond the round trip.
static void test_encoder_matches()
{
    ZgfxDecoder dec;
    Bytes out;
    // a 3-gram split across two messages is still found
    {
        ZgfxEncoder e;
        ZgfxDecoder d;
        Bytes a = test::random_bytes(1000, 21);
        a.push_back('P');
        a.push_back('Q');
        Bytes b = {'R', 'S'};
        const Bytes r = test::random_bytes(1000, 22);
        b.insert(b.end(), r.begin(), r.end());
        for (char c : std::string("PQRS"))
            b.push_back(static_cast<uint8_t>(c));
        CHECK(d.decompress(e.compress(a), &out) && out == a);
        const Bytes cb = e.compress(b);
        CHECK(d.decompress(cb, &out) && out == b);
        // the 2 + 1000 random bytes cost about 9 bits each; PQRS must not
        ZgfxEncoder lit;
        const Bytes cl = lit.compress(b);  // no history: literals only
        CHECK(cb.size() + 2 <= cl.size());
    }
    // the last 3 bytes of a message are indexed for the next one
    {
        ZgfxEncoder e;
        ZgfxDecoder d;
        Bytes a = test::random_bytes(1000, 26);
        for (char c : std::string("XYZ"))
            a.push_back(static_cast<uint8_t>(c));
        Bytes b = test::random_bytes(1000, 27);
        for (char c : std::string("XYZ"))
            b.push_back(static_cast<uint8_t>(c));
        CHECK(d.decompress(e.compress(a), &out) && out == a);
        const Bytes cb = e.compress(b);
        CHECK(d.decompress(cb, &out) && out == b);
        ZgfxEncoder lit;
        CHECK(cb.size() < lit.compress(b).size());
    }
    // a match of exactly 3 bytes at the very end of the data
    {
        ZgfxEncoder e;
        Bytes d = test::random_bytes(500, 23);
        const Bytes far = {'k', 'l', 'm'};
        d.insert(d.end(), far.begin(), far.end());
        const Bytes mid = test::random_bytes(500, 24);
        d.insert(d.end(), mid.begin(), mid.end());
        d.push_back('k');
        d.push_back('l');
        d.push_back('z');
        d.insert(d.end(), far.begin(), far.end());  // ends in a 3-byte match
        const Bytes c = e.compress(d);
        CHECK(dec.decompress(c, &out) && out == d);
        ZgfxEncoder base;
        Bytes nofar = d;
        nofar[d.size() - 1] = 'q';  // no match for the tail
        CHECK(c.size() < base.compress(nofar).size());
    }
    // matches never reach beyond the decoder history
    {
        ZgfxEncoder e;
        ZgfxDecoder d;
        const Bytes a = test::random_bytes(3000, 25);
        CHECK(d.decompress(e.compress(a), &out));
        for (int i = 0; i < 40; i++) {
            const Bytes r = test::random_bytes(65000, 100 + static_cast<uint32_t>(i));
            CHECK(d.decompress(e.compress(r), &out) && out == r);
        }
        const Bytes c = e.compress(a);
        CHECK(d.decompress(c, &out) && out == a);
    }
}

// The encoder output is fixed for given input: any change to the matching
// shows up here. Update the digests only on a deliberate encoder change, after
// checking the sizes did not grow.
static void test_encoder_golden()
{
    struct G
    {
        const char* name;
        uint64_t digest;
        size_t size;
    };
    std::vector<std::pair<std::string, Bytes>> outs;
    {
        ZgfxEncoder e;
        outs.emplace_back("text1k", e.compress(text(1000)));
    }
    {
        ZgfxEncoder e;
        outs.emplace_back("text200k", e.compress(text(200000)));
    }
    {
        ZgfxEncoder e;
        outs.emplace_back("zeros", e.compress(Bytes(100000, 0)));
    }
    {
        // repeats at the last distance and at several older ones
        Bytes d;
        for (int i = 0; i < 400; i++) {
            const char* parts[] = {"abc", "abcd", "xyzabc", "q"};
            const char* p = parts[(i * 7) % 4];
            d.insert(d.end(), p, p + std::strlen(p));
            d.push_back(static_cast<uint8_t>(i));
        }
        ZgfxEncoder e;
        outs.emplace_back("mixed", e.compress(d));
    }
    {
        // a stream longer than twice the history: the window is trimmed
        ZgfxEncoder e;
        ZgfxDecoder dec;
        Bytes all;
        const Bytes block = test::random_bytes(65000, 3);
        for (int i = 0; i < 90; i++) {
            Bytes m = block;
            m[static_cast<size_t>(i) * 700] ^= 0x5A;
            const Bytes c = e.compress(m);
            Bytes out;
            CHECK(dec.decompress(c, &out) && out == m);
            all.insert(all.end(), c.begin(), c.end());
        }
        outs.emplace_back("long", all);
    }
    for (size_t n : {size_t{65535}, size_t{65536}, size_t{131070}}) {
        ZgfxEncoder e;
        ZgfxDecoder dec;
        const Bytes t = text(n);
        const Bytes c = e.compress(t);
        Bytes out;
        CHECK(dec.decompress(c, &out) && out == t);
        outs.emplace_back("text" + std::to_string(n), c);
    }
    const G want[] = {
        {"text1k", 0x455bd022ab5aafa1ull, 188},     {"text200k", 0xc508e2c6944c6449ull, 26573},
        {"zeros", 0x77bfe4272a584d46ull, 30},       {"mixed", 0x66459404e045e543ull, 679},
        {"long", 0x61e110f58f2a8513ull, 73370},      {"text65535", 0xc7c9ad937af0ac0dull, 8761},
        {"text65536", 0x1a4577a5618345e3ull, 8779}, {"text131070", 0x2aca739e3b3c4e12ull, 17423},
    };
    for (size_t i = 0; i < outs.size(); i++) {
        const uint64_t dg = fnv(outs[i].second);
        if (dg != want[i].digest || outs[i].second.size() != want[i].size) {
            std::printf("  golden %s: digest 0x%016llx size %zu\n", outs[i].first.c_str(),
                        static_cast<unsigned long long>(dg), outs[i].second.size());
            CHECK(false);
        }
    }
}

int main()
{
    test_roundtrips();
    test_history_across_messages();
    test_compression_ratio();
    test_malformed();
    test_unencoded_run();
    test_spec_fox_multipart();
    test_literal_tokens();
    test_match_distances();
    test_match_lengths();
    test_padding();
    test_decoder_errors();
    test_run_in_history();
    test_longest_length();
    test_history_wrap();
    test_raw_longer_than_history();
    test_decoder_bit_edges();
    test_encoder_matches();
    test_encoder_golden();
    return test::result();
}
