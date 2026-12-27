// SPDX-License-Identifier: GPL-3.0-or-later
// AudioPlayer on SDL's own output (its "dummy" driver: no device, a thread
// takes the sound): opens, starts, plays out, counts the gap at the end.
// What it does when is test_audio_player.cpp's, in made up time; here
// nothing depends on how fast the machine is.
#include <SDL3/SDL.h>

#include <cstdio>
#include <functional>

#include "app/audio_player.h"
#include "check.h"

using namespace urdpc;

namespace {

bool wait_until(const std::function<bool()>& f)
{
    const uint64_t t = SDL_GetTicks();
    while (!f()) {
        if (SDL_GetTicks() - t > 30'000)
            return false;
        SDL_Delay(2);
    }
    return true;
}

}  // namespace

int main()
{
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");  // what urdpc asks for
    if (!SDL_Init(SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }
    {
        AudioSettings s;
        s.prebuffer_ms = 40;
        s.max_ms = 300;
        AudioPlayer p(s);
        AudioFormat f;
        f.tag = kWaveFormatPcm;
        f.channels = 2;
        f.rate = 48000;
        f.bits = 16;
        f.block_align = 4;
        f.avg_bytes_per_sec = 48000 * 4;
        const Bytes data(337 * 4, 0);  // 7 ms and a frame: no whole device period at the end
        SoundBlock b;
        b.format = &f;
        b.data = data;
        // below the cushion: the output takes nothing
        for (int i = 0; i < 3; i++)
            p.play(b);
        SDL_Delay(50);
        CHECK_EQ(p.stats().queued_ms, 21u);
        for (int i = 0; i < 9; i++)
            p.play(b);
        CHECK(wait_until([&] { return p.stats().queued_ms == 0 && p.stats().gaps >= 1; }));
        const AudioStats st = p.stats();
        std::printf("played out: %llu blocks, %llu dropped, %llu gaps\n", static_cast<unsigned long long>(st.blocks),
                    static_cast<unsigned long long>(st.dropped_blocks), static_cast<unsigned long long>(st.gaps));
        CHECK(st.blocks == 12 && st.dropped_blocks == 0 && st.device_ms > 0);
    }
    SDL_Quit();
    return test::result();
}
