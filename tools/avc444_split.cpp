// SPDX-License-Identifier: GPL-3.0-or-later
// Splits raw 4:4:4 video (yuv444p frames, as ffmpeg writes them) into the
// two 4:2:0 views of AVC444 (codec/avc444.h), raw yuv420p each, for making
// test streams (tests/data/avc444/README.md); with -c combines two decoded
// views back to yuv444p (-r: with the reverse filter), to measure quality.
//
// usage: urdpc-avc444-split v1|v2 WIDTH HEIGHT MAIN.yuv AUX.yuv < in.yuv
//        urdpc-avc444-split -c[r] v1|v2 WIDTH HEIGHT MAIN.yuv AUX.yuv > out.yuv
//        urdpc-avc444-split -p FRAMES WIDTH HEIGHT > src.yuv
//          (the tests' source, tests/avc444_pattern.h, as yuv444p)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "avc444_pattern.h"
#include "codec/avc444.h"

using namespace urdpc;

int main(int argc, char** argv)
{
    if (argc == 5 && std::strcmp(argv[1], "-p") == 0) {
        const auto frames = static_cast<uint32_t>(std::atoi(argv[2]));
        const auto w = static_cast<uint32_t>(std::atoi(argv[3]));
        const auto h = static_cast<uint32_t>(std::atoi(argv[4]));
        std::vector<uint8_t> out(3 * static_cast<size_t>(w) * h);
        for (uint32_t f = 0; f < frames; f++) {
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++) {
                    uint8_t c[3];
                    avc444_pattern_yuv(x, y, f, c);
                    for (int i = 0; i < 3; i++)
                        out[(static_cast<size_t>(i) * h + y) * w + x] = c[i];
                }
            if (std::fwrite(out.data(), 1, out.size(), stdout) != out.size())
                return 1;
        }
        return 0;
    }
    bool combine = false, filter = false;
    if (argc == 7 && (std::strcmp(argv[1], "-c") == 0 || std::strcmp(argv[1], "-cr") == 0)) {
        combine = true;
        filter = argv[1][2] == 'r';
        argv++, argc--;
    }
    if (argc != 6 || (std::strcmp(argv[1], "v1") != 0 && std::strcmp(argv[1], "v2") != 0)) {
        std::fprintf(stderr, "usage: urdpc-avc444-split [-c|-cr] v1|v2 WIDTH HEIGHT MAIN.yuv AUX.yuv\n");
        return 2;
    }
    const Avc444Version v = argv[1][1] == '1' ? Avc444Version::V1 : Avc444Version::V2;
    const auto w = static_cast<uint32_t>(std::atoi(argv[2]));
    const auto h = static_cast<uint32_t>(std::atoi(argv[3]));
    if (!w || !h || w % 16 || h % 16) {
        std::fprintf(stderr, "the size must be a multiple of 16\n");
        return 2;
    }
    FILE* fm = std::fopen(argv[4], combine ? "rb" : "wb");
    FILE* fa = std::fopen(argv[5], combine ? "rb" : "wb");
    if (!fm || !fa) {
        std::fprintf(stderr, "cannot open %s\n", fm ? argv[5] : argv[4]);
        return 1;
    }
    const size_t n = static_cast<size_t>(w) * h, q = n / 4;
    std::vector<uint8_t> src(3 * n), main(n + 2 * q), aux(n + 2 * q);
    ConstPlanes s;
    Planes m, a;
    for (int i = 0; i < 3; i++) {
        s.p[i] = src.data() + i * n, s.stride[i] = static_cast<int>(w);
        const size_t off = i == 0 ? 0 : n + (i - 1) * q;
        m.p[i] = main.data() + off, a.p[i] = aux.data() + off;
        m.stride[i] = a.stride[i] = static_cast<int>(i == 0 ? w : w / 2);
    }
    int frames = 0;
    if (combine) {
        Planes d;
        std::vector<uint8_t> out(3 * n);
        for (int i = 0; i < 3; i++)
            d.p[i] = out.data() + i * n, d.stride[i] = static_cast<int>(w);
        while (std::fread(main.data(), 1, main.size(), fm) == main.size() &&
               std::fread(aux.data(), 1, aux.size(), fa) == aux.size()) {
            avc444_combine(v, m, a, w, h, filter, d);
            if (std::fwrite(out.data(), 1, out.size(), stdout) != out.size())
                return 1;
            frames++;
        }
        std::fprintf(stderr, "%d frames\n", frames);
        return frames ? 0 : 1;
    }
    while (std::fread(src.data(), 1, src.size(), stdin) == src.size()) {
        avc444_split(v, s, w, h, m, a);
        if (std::fwrite(main.data(), 1, main.size(), fm) != main.size() ||
            std::fwrite(aux.data(), 1, aux.size(), fa) != aux.size()) {
            std::fprintf(stderr, "write failed\n");
            return 1;
        }
        frames++;
    }
    std::fclose(fm);
    std::fclose(fa);
    std::fprintf(stderr, "%d frames\n", frames);
    return frames ? 0 : 1;
}
