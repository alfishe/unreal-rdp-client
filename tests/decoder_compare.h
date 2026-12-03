// SPDX-License-Identifier: GPL-3.0-or-later
// A decoder against OpenH264 on the test streams (test_linux_hw_decoders,
// test_lavc_decoder): H.264 is decoded bit exactly, so every picture must be
// the same, sample for sample, and come out for the same access units. Also
// one decoder fed streams of different sizes one after the other (made again
// at each size), and the stream's range taken as OpenH264 takes it. Streams
// with B pictures are shown reordered, which OpenH264 (without delay) does
// not: their pictures are checked against ffmpeg's, in the order shown, by
// their hashes (h264dpb/*.fnv, see its README.md). Then a stream without
// them after those: its first picture is the one handed out, not one held.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "app/video_decoder.h"
#include "check.h"
#include "codec/h264.h"

namespace urdpc::dectest {

// the environment switches (A/B) set and cleared, on every platform
inline void set_env(const char* name, const char* value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

inline void unset_env(const char* name)
{
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}


inline Bytes read_file(const std::string& name)
{
    Bytes b;
    FILE* f = std::fopen((std::string(URDPC_TEST_DATA_DIR) + "/" + name).c_str(), "rb");
    if (!f)
        return b;
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        b.insert(b.end(), buf, buf + n);
    std::fclose(f);
    return b;
}

inline bool same(const DecodedPicture& a, const DecodedPicture& b)
{
    if (a.width != b.width || a.height != b.height || a.full_range != b.full_range || a.bt601 != b.bt601)
        return false;
    const PlanarPicture* pa = a.planar();
    const PlanarPicture* pb = b.planar();
    if (!pa || !pb)
        return false;
    for (int i = 0; i < 3; i++) {
        const uint32_t w = i ? (a.width + 1) / 2 : a.width, h = i ? (a.height + 1) / 2 : a.height;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                if (pa->plane[i][static_cast<size_t>(y) * pa->stride[i] + x] !=
                    pb->plane[i][static_cast<size_t>(y) * pb->stride[i] + x])
                    return false;
    }
    return true;
}

// decodes `file` with both: the number of pictures compared
inline int compare(VideoDecoder& hw, const std::string& file)
{
    std::string err;
    auto sw = make_software_decoder(&err);
    CHECK(sw != nullptr);
    if (!sw)
        return 0;
    const Bytes s = read_file(file);
    CHECK(!s.empty());
    int pictures = 0, differ = 0, unmatched = 0;
    for (const Bytes& au : split_access_units(s)) {
        DecodedPicture a, b;
        const bool ok_hw = hw.decode(au, &a);
        const bool ok_sw = sw->decode(au, &b);
        CHECK(ok_hw && ok_sw);
        if (static_cast<bool>(a) != static_cast<bool>(b))
            unmatched++;
        if (a && b) {
            pictures++;
            if (!same(a, b))
                differ++;
        }
    }
    std::printf("  %s: %d pictures, %d differ, %d not shown by both\n", file.c_str(), pictures, differ, unmatched);
    CHECK(pictures > 0 && differ == 0 && unmatched == 0);
    return pictures;
}

// FNV-1a 64 of a picture's Y, U and V rows, as h264dpb/*.fnv has them
inline uint64_t picture_hash(const DecodedPicture& p)
{
    uint64_t x = 0xcbf29ce484222325ull;
    const PlanarPicture* pp = p.planar();
    for (int i = 0; pp && i < 3; i++) {
        const uint32_t w = i ? (p.width + 1) / 2 : p.width, h = i ? (p.height + 1) / 2 : p.height;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t c = 0; c < w; c++) {
                x ^= pp->plane[i][static_cast<size_t>(y) * pp->stride[i] + c];
                x *= 0x100000001b3ull;
            }
    }
    return x;
}

// `file` with B pictures: the pictures shown, in order, are ffmpeg's in
// order (the last few still held back when the stream ends; a decoder that
// decoded another stream before shows that one's last first)
inline void compare_reordered(VideoDecoder& hw, const std::string& file, const std::string& hashes)
{
    std::vector<uint64_t> want;
    const Bytes text = read_file(hashes);
    std::string line;
    for (uint8_t c : text) {
        if (c == '\n') {
            want.push_back(std::stoull(line, nullptr, 16));
            line.clear();
        } else {
            line.push_back(static_cast<char>(c));
        }
    }
    const Bytes s = read_file(file);
    CHECK(!s.empty() && !want.empty());
    size_t shown = 0, wrong = 0, earlier = 0;
    for (const Bytes& au : split_access_units(s)) {
        DecodedPicture a;
        CHECK(hw.decode(au, &a));
        if (!a)
            continue;
        const uint64_t hash = picture_hash(a);
        if (shown == 0 && hash != want[0] && earlier < 4) {
            earlier++;  // the stream before's
            continue;
        }
        if (shown >= want.size() || hash != want[shown])
            wrong++;
        shown++;
    }
    std::printf("  %s: %zu of %zu pictures shown (%zu of the stream before), %zu wrong or out of order\n",
                file.c_str(), shown, want.size(), earlier, wrong);
    CHECK(wrong == 0 && shown + 4 >= want.size());
}

inline const char* const kReordered[] = {"h264dpb/bframes", "h264dpb/bpyramid"};

inline const char* const kStreams[] = {
    "h264/baseline_176x144.h264",   "h264/high_200x120.h264",     "h264/fade_200x120.h264",
    "h264/motion4x4_320x240.h264",  "h264/motion8x8_320x240.h264", "avc444/main.h264",
    "avc444/aux_v2.h264",           "h264dpb/refs4_weightp.h264",  "h264dpb/cqm_jvt.h264",
    "h264dpb/cqm_custom.h264",      "h264dpb/slices_cavlc.h264",   "h264dpb/ltr_openh264.h264",
};

inline bool try_decoder(const char* what, const std::function<std::unique_ptr<VideoDecoder>(std::string*)>& make)
{
    std::string err;
    auto all = make(&err);
    if (!all) {
        std::printf("%s: %s: skipped\n", what, err.c_str());
        return false;
    }
    std::printf("%s\n", all->name().c_str());
    for (const char* f : kStreams) {
        // a decoder per stream, and one for them all in turn
        auto one = make(&err);
        CHECK(one != nullptr);
        if (one)
            compare(*one, f);
        compare(*all, f);
    }
    for (const char* f : kReordered) {
        auto one = make(&err);
        CHECK(one != nullptr);
        if (one)
            compare_reordered(*one, std::string(f) + ".h264", std::string(f) + ".fnv");
        compare_reordered(*all, std::string(f) + ".h264", std::string(f) + ".fnv");
    }
    // after reordered pictures still held: the next stream's IDR picture
    // (the same size: no new decoder that drops them) shows them all at
    // once, the last of them (that picture) is the one handed out, as
    // OpenH264 shows it
    compare(*all, "h264/motion4x4_320x240.h264");
    return true;
}

}  // namespace urdpc::dectest
