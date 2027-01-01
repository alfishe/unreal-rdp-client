// SPDX-License-Identifier: GPL-3.0-or-later
// The canvas publisher (picture_pixels.h), the platform's own: every picture
// it hands out equals the canvas at its publish, whatever pictures are still
// held (shown) and whatever damage was told since a buffer was written last.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "app/picture_pixels.h"
#include "check.h"

#if defined(__APPLE__)
#include <CoreVideo/CoreVideo.h>
#endif

using namespace urdpc;

namespace {

// the picture's pixels, B G R A rows of width * 4
std::vector<uint8_t> read_back(const DecodedPicture& p)
{
    std::vector<uint8_t> out(static_cast<size_t>(p.width) * p.height * 4);
#if defined(__APPLE__)
    auto* pb = static_cast<CVPixelBufferRef>(p.handle.get());
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return {};
    const auto* data = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pb));
    const size_t stride = CVPixelBufferGetBytesPerRow(pb);
    for (uint32_t y = 0; y < p.height; ++y)
        std::memcpy(out.data() + static_cast<size_t>(y) * p.width * 4, data + y * stride, p.width * 4);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
#else
    const RgbPicture* rp = p.rgb();
    if (!rp)
        return {};
    for (uint32_t y = 0; y < p.height; ++y)
        std::memcpy(out.data() + static_cast<size_t>(y) * p.width * 4, rp->data + static_cast<size_t>(y) * rp->stride,
                    p.width * 4);
#endif
    return out;
}

bool same(const DecodedPicture& p, const Image& im)
{
    return p.width == im.width && p.height == im.height && read_back(p) == im.px;
}

// random fills (told as damage), random pictures kept a while or let go;
// `big`: now and then all of it changed, or told as unknown
void test_random(uint32_t seed, bool big)
{
    std::mt19937 rng(seed);
    auto pick = [&](uint32_t n) { return static_cast<uint32_t>(rng() % n); };
    const uint32_t w = 800, h = 480;
    Canvas c(w, h);
    auto pub = make_canvas_publisher(0);
    std::string err;
    struct Held
    {
        DecodedPicture pic;
        Image im;
        int since;
    };
    std::vector<Held> held;
    DecodedPicture p = pub->publish(c.image(), nullptr, &err);
    Image shown = c.image();
    CHECK(p && same(p, shown));
    int bad = 0, changed = 0;
    for (int i = 0; i < 400; ++i) {
        std::vector<GfxRect> damage;
        const uint32_t n = pick(4);  // none too: published again unchanged
        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t x = pick(w + 20), y = pick(h + 20);  // over the edges too
            const GfxRect r{static_cast<uint16_t>(x), static_cast<uint16_t>(y), static_cast<uint16_t>(x + 1 + pick(60)),
                            static_cast<uint16_t>(y + 1 + pick(40))};
            c.fill(r, rng() | 0xFF000000u);
            damage.push_back(r);
        }
        // now and then a big change: the whole of a buffer written again
        if (big && pick(25) == 0) {
            c.fill({0, 0, static_cast<uint16_t>(w), static_cast<uint16_t>(h)}, rng());
            damage.push_back({0, 0, static_cast<uint16_t>(w), static_cast<uint16_t>(h)});
        }
        held.push_back({p, shown, i});  // the one shown until now, held a while longer
        p = pub->publish(c.image(), big && pick(30) == 0 ? nullptr : &damage, &err);
        shown = c.image();
        if (!p || !same(p, shown))
            bad++;
        // what is held never changes meanwhile: checked as it is let go
        // (8 steps at most: fewer rectangles missed than make a whole copy)
        while (!held.empty() && (held.size() > pick(4) || i - held.front().since >= 8)) {
            if (!same(held.front().pic, held.front().im))
                changed++;
            held.erase(held.begin());
        }
    }
    CHECK(bad == 0);
    CHECK(changed == 0);
    // without big changes only new buffers are copied whole: at most 4 held,
    // the one shown and the one written
    if (!big)
        CHECK(pub->copies_whole() <= 6);
}

// pictures held are not written: each keeps what it showed
void test_held_kept()
{
    Canvas c(160, 8);
    auto pub = make_canvas_publisher(0);
    std::string err;
    std::vector<DecodedPicture> kept;
    std::vector<Image> want;
    for (uint32_t i = 0; i < 10; ++i) {
        const GfxRect r{static_cast<uint16_t>(i), 0, static_cast<uint16_t>(i + 1), 8};
        c.fill(r, 0xFF000000u | (i * 20));
        const std::vector<GfxRect> d{r};
        kept.push_back(pub->publish(c.image(), i ? &d : nullptr, &err));
        want.push_back(c.image());
    }
    for (size_t i = 0; i < kept.size(); ++i)
        CHECK(kept[i] && same(kept[i], want[i]));
    // all let go: a small change copies only itself (no new whole copy)
    kept.clear();
    const uint64_t whole = pub->copies_whole();
    for (uint32_t i = 0; i < 5; ++i) {
        c.fill({0, 0, 1, 1}, 0xFF0000FFu + i);
        const std::vector<GfxRect> d{{0, 0, 1, 1}};
        DecodedPicture p = pub->publish(c.image(), &d, &err);
        CHECK(p && same(p, c.image()));
    }
    // the buffers that held older pictures still get the damage they missed
    CHECK(pub->copies_whole() == whole);
    // another size: buffers of that size
    Canvas big(40, 20);
    big.fill({3, 3, 9, 9}, 0xFF123456u);
    DecodedPicture p = pub->publish(big.image(), nullptr, &err);
    CHECK(p && same(p, big.image()));
}

// a buffer let go is not written again before the settle time
void test_settle()
{
    Canvas c(64, 32);
    auto pub = make_canvas_publisher(30);
    std::string err;
    const std::vector<GfxRect> d{{0, 0, 1, 1}};
    const void* first = pub->publish(c.image(), nullptr, &err).handle.get();  // let go at once
    c.fill({0, 0, 1, 1}, 0xFF00FF00u);
    DecodedPicture p = pub->publish(c.image(), &d, &err);
    CHECK(p && p.handle.get() != first && same(p, c.image()));
    p = {};
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const uint64_t whole = pub->copies_whole();
    c.fill({0, 0, 1, 1}, 0xFF0000FFu);
    p = pub->publish(c.image(), &d, &err);
    // the first buffer again, brought up to date with the damage it missed
    CHECK(p && p.handle.get() == first && same(p, c.image()));
    CHECK(pub->copies_whole() == whole);
    // let go right after it was written: it settles again, from when a
    // publish sees it let go
    p = {};
    c.fill({0, 0, 1, 1}, 0xFFFF0000u);
    p = pub->publish(c.image(), &d, &err);
    CHECK(p && p.handle.get() != first && same(p, c.image()));
}

// a buffer that missed many rectangles, or more than half of the canvas, is
// copied whole (one straight copy, overlaps not copied again); `d` changed
// since its last write: was it copied whole?
bool whole_after(const std::vector<GfxRect>& d)
{
    Canvas c(400, 100);
    auto pub = make_canvas_publisher(0);
    std::string err;
    DecodedPicture a = pub->publish(c.image(), nullptr, &err);
    DecodedPicture b = pub->publish(c.image(), nullptr, &err);  // two buffers
    for (const GfxRect& r : d)
        c.fill(r, 0xFF00FF00u);
    b = {};  // b's buffer free; it missed d only (a's: held)
    const uint64_t whole = pub->copies_whole();
    DecodedPicture p = pub->publish(c.image(), &d, &err);
    CHECK(p && same(p, c.image()));
    return pub->copies_whole() == whole + 1;
}

void test_whole_when_much()
{
    auto small = [](int n) {
        std::vector<GfxRect> d;
        for (int i = 0; i < n; ++i)  // 6 pixels each, far below half
            d.push_back({static_cast<uint16_t>(i * 6), 0, static_cast<uint16_t>(i * 6 + 1), 6});
        return d;
    };
    CHECK(!whole_after(small(64)));
    CHECK(whole_after(small(65)));
    CHECK(!whole_after({{0, 0, 200, 50}, {200, 0, 400, 50}}));  // half
    CHECK(whole_after({{0, 0, 200, 51}, {200, 0, 400, 50}}));   // a row more
    // what a buffer missed counts from its last write: two buffers taking
    // turns, each misses two changes of 20 %, copied as rectangles
    Canvas c(400, 100);
    auto pub = make_canvas_publisher(0);
    std::string err;
    const std::vector<GfxRect> none;
    DecodedPicture a = pub->publish(c.image(), nullptr, &err);
    DecodedPicture b = pub->publish(c.image(), &none, &err);  // nothing changed: a's buffer stays up to date
    const uint64_t whole = pub->copies_whole();
    for (int i = 0; i < 6; ++i) {
        const std::vector<GfxRect> d{{0, 0, 400, 20}};
        c.fill(d[0], 0xFF000000u + static_cast<uint32_t>(i));
        (i % 2 ? a : b) = {};  // the older one let go, written next
        DecodedPicture p = pub->publish(c.image(), &d, &err);
        CHECK(p && same(p, c.image()));
        (i % 2 ? a : b) = p;
    }
    CHECK(pub->copies_whole() == whole);
}

}  // namespace

// After a burst (many buffers held at once) the ring shrinks back to a few
// once they have been let go for a second
void test_shrinks_after_burst()
{
    Canvas c(64, 32);
    auto pub = make_canvas_publisher(0);
    std::string err;
    {
        std::vector<DecodedPicture> held;
        for (int i = 0; i < 8; i++)
            held.push_back(pub->publish(c.image(), nullptr, &err));
        CHECK(pub->buffers() == 8);
    }
    DecodedPicture p = pub->publish(c.image(), nullptr, &err);  // all let go now
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    p = pub->publish(c.image(), nullptr, &err);
    CHECK(p && same(p, c.image()));
    std::printf("buffers after a burst of 8: %zu\n", pub->buffers());
    CHECK(pub->buffers() <= 3);
}

// Pictures in memory: every buffer of a canvas is one surface (a presenter
// keeps one texture for it), another canvas's is another one, and no serial
// comes twice, also from a publisher made where one was before. A shown
// picture at a time: the ring stays at the one shown and the one written.
void test_memory_one_surface()
{
#if !defined(__APPLE__)
    std::vector<uint64_t> surfaces, serials;
    for (int k = 0; k < 3; k++) {
        Canvas c(64, 32);
        auto pub = make_canvas_publisher();
        std::string err;
        DecodedPicture shown, before;
        for (int i = 0; i < 20; i++) {
            DecodedPicture p = pub->publish(c.image(), nullptr, &err);
            CHECK(p && p.rgb());
            if (!p || !p.rgb())
                return;
            if (!i)
                surfaces.push_back(p.surface);
            CHECK(p.surface == surfaces.back());
            serials.push_back(p.rgb()->serial);
            before = std::move(shown);
            shown = std::move(p);
        }
        std::printf("buffers with two pictures held: %zu\n", pub->buffers());
        CHECK(pub->buffers() <= 3);
    }
    std::sort(surfaces.begin(), surfaces.end());
    CHECK(std::adjacent_find(surfaces.begin(), surfaces.end()) == surfaces.end());
    std::sort(serials.begin(), serials.end());
    CHECK(std::adjacent_find(serials.begin(), serials.end()) == serials.end());
#endif
}

int main()
{
    test_memory_one_surface();
    test_settle();
    test_whole_when_much();
    test_held_kept();
    test_shrinks_after_burst();
    for (uint32_t seed = 1; seed <= 6; ++seed) {
        test_random(seed, false);
        test_random(seed, true);
    }
    return test::result();
}
