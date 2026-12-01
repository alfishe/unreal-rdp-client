// SPDX-License-Identifier: GPL-3.0-or-later
// Decoding speed of an H.264 file (Annex B), access unit by access unit:
//   urdpc-decode-bench FILE [sw|sw-c|hw|sw-copy|sw-i420] [ROUNDS]
// (sw: FFmpeg's decoder where its library is, else OpenH264; with
// URDPC_NO_LAVC=1 OpenH264; sw-c: OpenH264 without SIMD; sw-copy: the
// software decoder with --no-sw-zero-copy; sw-i420: with its pictures as
// I420 in its own memory, as off macOS)
// prints the time per picture (median, p95, max, mean) and pictures per
// second on one core, and for the software decoder a hash of the pictures
// (FNV-1a 64 over the Y, U, V rows of every picture of the first round, as
// ffmpeg's -f rawvideo output of the same file hashes). Each round decodes the whole file again (it should
// start with an IDR frame). For profiling: run it under perf.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "app/video_decoder.h"
#include "present/picture.h"
#include "codec/h264.h"

using namespace urdpc;

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s FILE [sw|sw-c|hw|sw-copy|sw-i420] [ROUNDS]\n", argv[0]);
        return 2;
    }
    const std::string mode = argc > 2 ? argv[2] : "sw";
    const int rounds = argc > 3 ? std::max(1, std::atoi(argv[3])) : 1;
    FILE* f = std::fopen(argv[1], "rb");
    if (!f) {
        std::perror(argv[1]);
        return 1;
    }
    Bytes data;
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
        data.insert(data.end(), buf, buf + n);
    std::fclose(f);
    const auto aus = split_access_units(data);
    const DecoderChoice choice = mode == "hw"     ? DecoderChoice::Hardware
                                 : mode == "sw-c" ? DecoderChoice::SoftwareC
                                                  : DecoderChoice::Software;
    set_software_zero_copy(mode != "sw-copy");
    set_software_surfaces(mode != "sw-i420");
    std::string err;
    auto d = make_video_decoder(choice, VideoRange::Auto, &err);
    if (!d) {
        std::fprintf(stderr, "no decoder: %s\n", err.c_str());
        return 1;
    }
    std::vector<double> ms;
    int errors = 0;
    uint32_t w = 0, h = 0;
    uint64_t hash = 0xcbf29ce484222325ull;
    auto add = [&](const uint8_t* p, int stride, uint32_t cw, uint32_t ch) {
        for (uint32_t r = 0; r < ch; r++)
            for (uint32_t x = 0; x < cw; x++)
                hash = (hash ^ p[static_cast<size_t>(r) * static_cast<size_t>(stride) + x]) * 0x100000001b3ull;
    };
    bool hashed = false;
    std::chrono::steady_clock::duration hashing{};  // left out of the rate
    const auto start = std::chrono::steady_clock::now();
    for (int r = 0; r < rounds; r++) {
        for (const auto& au : aus) {
            DecodedPicture p;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = d->decode(au, &p);
            const auto t1 = std::chrono::steady_clock::now();
            if (!ok)
                errors++;
            if (p) {
                ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
                w = p.width;
                h = p.height;
                if (const PlanarPicture* pp = p.planar(); pp && r == 0) {
                    const auto h0 = std::chrono::steady_clock::now();
                    hashed = true;
                    add(pp->plane[0], pp->stride[0], w, h);
                    add(pp->plane[1], pp->stride[1], (w + 1) / 2, (h + 1) / 2);
                    add(pp->plane[2], pp->stride[2], (w + 1) / 2, (h + 1) / 2);
                    hashing += std::chrono::steady_clock::now() - h0;
                }
            }
        }
    }
    const double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - start - hashing).count();
    if (ms.empty()) {
        std::fprintf(stderr, "no pictures (%d errors)\n", errors);
        return 1;
    }
    double sum = 0;
    for (double v : ms)
        sum += v;
    std::vector<double> s = ms;
    std::sort(s.begin(), s.end());
    auto at = [&](double q) { return s[std::min(s.size() - 1, static_cast<size_t>(q * static_cast<double>(s.size())))]; };
    std::printf("%s: %zu pictures %ux%u, %d errors; ms per picture p50 %.2f p95 %.2f max %.2f mean %.2f; %.0f fps\n",
                d->name().c_str(), ms.size(), w, h, errors, at(0.5), at(0.95), s.back(), sum / static_cast<double>(ms.size()),
                static_cast<double>(ms.size()) / total);
    if (hashed)
        std::printf("hash %016llx\n", static_cast<unsigned long long>(hash));
    return errors ? 1 : 0;
}
