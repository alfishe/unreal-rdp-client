// SPDX-License-Identifier: GPL-3.0-or-later
// The AVC444 reference (codec/avc444.h): 4:4:4 split into the two views and
// combined back is exact but for the even/even chroma sample (the average,
// or the reverse filter's value); the split fills every sample of both
// views; and the auxiliary view's layout at a few places named in the
// header, for both versions.
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "check.h"
#include "codec/avc444.h"

using namespace urdpc;

namespace {

// planes inside a larger buffer (a border of kPad samples, filled with a
// guard value), so writes outside a plane are seen; the source's guard
// differs from the views', and the views' from the combined picture's, so
// samples read from beyond an input and written beyond an output are seen
// too
constexpr uint32_t kPad = 8;
constexpr uint8_t kGuard = 0xa5, kSourceGuard = 0x3c, kOutGuard = 0x5a;

struct Pic
{
    uint32_t w, h;
    bool chroma_full;  // 4:4:4, else 4:2:0
    uint8_t guard;
    std::vector<uint8_t> buf[3];
    Pic(uint32_t w_, uint32_t h_, bool full, uint8_t fill = 0, uint8_t guard_ = kGuard)
        : w(w_), h(h_), chroma_full(full), guard(guard_)
    {
        for (int i = 0; i < 3; i++) {
            buf[i].assign(static_cast<size_t>(stride(i)) * (ch(i) + 2 * kPad), guard);
            for (uint32_t y = 0; y < ch(i); y++)
                for (uint32_t x = 0; x < cw(i); x++)
                    at(i, x, y) = fill;
        }
    }
    uint32_t cw(int i) const { return i == 0 || chroma_full ? w : w / 2; }
    uint32_t ch(int i) const { return i == 0 || chroma_full ? h : h / 2; }
    uint32_t stride(int i) const { return cw(i) + 2 * kPad; }
    size_t offset(int i, uint32_t x, uint32_t y) const { return static_cast<size_t>(y + kPad) * stride(i) + x + kPad; }
    Planes planes()
    {
        Planes p;
        for (int i = 0; i < 3; i++)
            p.p[i] = buf[i].data() + offset(i, 0, 0), p.stride[i] = static_cast<int>(stride(i));
        return p;
    }
    uint8_t& at(int i, uint32_t x, uint32_t y) { return buf[i][offset(i, x, y)]; }
    // samples of the border that are not the guard
    int border_written() const
    {
        int n = 0;
        for (int i = 0; i < 3; i++)
            for (size_t k = 0; k < buf[i].size(); k++) {
                const size_t y = k / stride(i), x = k % stride(i);
                const bool inside = y >= kPad && y < kPad + ch(i) && x >= kPad && x < kPad + cw(i);
                n += !inside && buf[i][k] != guard;
            }
        return n;
    }
};

Pic random_444(uint32_t w, uint32_t h, unsigned seed)
{
    Pic p(w, h, true, 0, kSourceGuard);
    std::mt19937 rng(seed);
    for (int i = 0; i < 3; i++)
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                p.at(i, x, y) = static_cast<uint8_t>(rng());
    return p;
}

void roundtrip(Avc444Version v, uint32_t w, uint32_t h)
{
    Pic src = random_444(w, h, w * 31 + h);
    Pic main(w, h, false), aux(w, h, false), out(w, h, true, 0, kOutGuard);
    avc444_split(v, src.planes(), w, h, main.planes(), aux.planes());
    for (bool filter : {false, true}) {
        avc444_combine(v, main.planes(), aux.planes(), w, h, filter, out.planes());
        int wrong = 0;
        for (int c = 0; c < 3; c++)
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++) {
                    uint8_t want = src.at(c, x, y);
                    if (c > 0 && x % 2 == 0 && y % 2 == 0) {
                        const uint8_t a = main.at(c, x / 2, y / 2);
                        want = filter ? avc444_reverse(a, src.at(c, x + 1, y), src.at(c, x, y + 1),
                                                       src.at(c, x + 1, y + 1))
                                      : a;
                    }
                    wrong += out.at(c, x, y) != want;
                }
        if (wrong)
            std::fprintf(stderr, "v%d %ux%u filter %d: %d wrong\n", v == Avc444Version::V1 ? 1 : 2, w, h, filter,
                         wrong);
        CHECK_EQ(wrong, 0);
    }
    // the main view is AVC420's: Y, and the 2x2 averages (rounded down)
    int wrong_main = 0;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            wrong_main += main.at(0, x, y) != src.at(0, x, y);
    for (int c = 1; c < 3; c++)
        for (uint32_t y = 0; y < h / 2; y++)
            for (uint32_t x = 0; x < w / 2; x++) {
                const unsigned s = src.at(c, 2 * x, 2 * y) + src.at(c, 2 * x + 1, 2 * y) +
                                   src.at(c, 2 * x, 2 * y + 1) + src.at(c, 2 * x + 1, 2 * y + 1);
                wrong_main += main.at(c, x, y) != s / 4;
            }
    CHECK_EQ(wrong_main, 0);
    // nothing written outside the planes
    CHECK_EQ(main.border_written() + aux.border_written() + out.border_written() + src.border_written(), 0);
}

// every sample of both views is written (two fills that differ)
void fills_all(Avc444Version v, uint32_t w, uint32_t h)
{
    Pic src = random_444(w, h, 7);
    int unwritten = 0;
    Pic m0(w, h, false, 0x00), a0(w, h, false, 0x00), m1(w, h, false, 0xff), a1(w, h, false, 0xff);
    avc444_split(v, src.planes(), w, h, m0.planes(), a0.planes());
    avc444_split(v, src.planes(), w, h, m1.planes(), a1.planes());
    for (int i = 0; i < 3; i++)
        for (uint32_t y = 0; y < m0.ch(i); y++)
            for (uint32_t x = 0; x < m0.cw(i); x++)
                unwritten += (m0.at(i, x, y) != m1.at(i, x, y)) + (a0.at(i, x, y) != a1.at(i, x, y));
    CHECK_EQ(unwritten, 0);
}

// the layouts at named places (codec/avc444.h)
void layout()
{
    const uint32_t w = 64, h = 32;
    Pic src = random_444(w, h, 3);
    Pic main(w, h, false), aux(w, h, false);
    avc444_split(Avc444Version::V1, src.planes(), w, h, main.planes(), aux.planes());
    CHECK(aux.at(0, 5, 0) == src.at(1, 5, 1));    // row 0: U row 1
    CHECK(aux.at(0, 5, 7) == src.at(1, 5, 15));   // row 7: U row 15
    CHECK(aux.at(0, 5, 8) == src.at(2, 5, 1));    // row 8: V row 1
    CHECK(aux.at(0, 5, 16) == src.at(1, 5, 17));  // next group: U row 17
    CHECK(aux.at(0, 5, 31) == src.at(2, 5, 31));
    CHECK(aux.at(1, 3, 4) == src.at(1, 7, 8));  // U(2x+1, 2y)
    CHECK(aux.at(2, 3, 4) == src.at(2, 7, 8));
    avc444_split(Avc444Version::V2, src.planes(), w, h, main.planes(), aux.planes());
    CHECK(aux.at(0, 3, 9) == src.at(1, 7, 9));           // U(2x+1, y)
    CHECK(aux.at(0, w / 2 + 3, 9) == src.at(2, 7, 9));   // V from W/2
    CHECK(aux.at(1, 2, 4) == src.at(1, 8, 9));           // U(4x, 2y+1)
    CHECK(aux.at(1, w / 4 + 2, 4) == src.at(2, 8, 9));   // V from W/4
    CHECK(aux.at(2, 2, 4) == src.at(1, 10, 9));          // U(4x+2, 2y+1)
    CHECK(aux.at(2, w / 4 + 2, 4) == src.at(2, 10, 9));
}

void filter()
{
    // smooth chroma: the reversed value is near the average, which stays
    CHECK_EQ(avc444_reverse(100, 98, 101, 99), 100);
    // a sharp chroma edge (a coloured glyph's corner): 255 and three 0 average
    // to 63, the filter gets 252 back
    CHECK_EQ(avc444_reverse(63, 0, 0, 0), 252);
    // clamped below and above, and a change of 30 or more taken
    CHECK_EQ(avc444_reverse(40, 200, 200, 200), 0);
    CHECK_EQ(avc444_reverse(200, 0, 0, 0), 255);
    CHECK_EQ(avc444_reverse(64, 0, 0, 0), 255);  // 256
    // below the average by less than 30 (80 from 100): kept
    CHECK_EQ(avc444_reverse(100, 106, 107, 107), 100);
    CHECK_EQ(avc444_reverse(10, 200, 200, 200), 10);   // 0: changes it by 10, kept
    CHECK_EQ(avc444_reverse(250, 0, 0, 0), 250);      // 1000 clamped to 255: changes it by 5, kept
    // the cutoff: a change of 29 keeps the average, of 30 takes the value
    CHECK_EQ(avc444_reverse(100, 90, 90, 91), 100);  // 129
    CHECK_EQ(avc444_reverse(100, 90, 90, 90), 130);
}

}  // namespace

int main()
{
    for (Avc444Version v : {Avc444Version::V1, Avc444Version::V2}) {
        roundtrip(v, 16, 16);
        roundtrip(v, 64, 48);
        roundtrip(v, 1920, 1088);
        fills_all(v, 64, 48);
    }
    layout();
    filter();
    return test::result();
}
