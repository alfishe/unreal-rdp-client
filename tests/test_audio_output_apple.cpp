// SPDX-License-Identifier: GPL-3.0-or-later
// The macOS AudioUnit output: the render callback's work (the stream's bytes
// as they are, silence when paused or short), and, where an output device
// exists, the unit taking the queue at the real rate and nothing while paused
// (silence is played: nothing is heard).
#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "app/audio_output_apple.h"
#include "check.h"

using namespace urdpc;

namespace {

constexpr int kRate = 44100;
constexpr int kFrame = 4;  // 16 bit stereo

SDL_AudioStream* make_stream()
{
    const SDL_AudioSpec spec{SDL_AUDIO_S16LE, 2, kRate};
    return SDL_CreateAudioStream(&spec, &spec);
}

void test_fill()
{
    SDL_AudioStream* s = make_stream();
    CHECK(s);
    std::vector<uint8_t> in(1000);
    for (size_t i = 0; i < in.size(); ++i)
        in[i] = static_cast<uint8_t>(i * 7 + 1);
    CHECK(SDL_PutAudioStreamData(s, in.data(), static_cast<int>(in.size())));
    std::vector<uint8_t> out(600, 0xAA);
    CHECK(fill_from_stream(s, false, out.data(), 600) == 600);
    CHECK(std::equal(out.begin(), out.end(), in.begin()));
    // paused: silence, the queue untouched
    out.assign(600, 0xAA);
    CHECK(fill_from_stream(s, true, out.data(), 600) == 0);
    CHECK(std::all_of(out.begin(), out.end(), [](uint8_t v) { return v == 0; }));
    CHECK(SDL_GetAudioStreamQueued(s) == 400);
    // short: what is left, then silence
    out.assign(600, 0xAA);
    CHECK(fill_from_stream(s, false, out.data(), 600) == 400);
    CHECK(std::equal(out.begin(), out.begin() + 400, in.begin() + 600));
    CHECK(std::all_of(out.begin() + 400, out.end(), [](uint8_t v) { return v == 0; }));
    SDL_DestroyAudioStream(s);
}

int queued_ms(SDL_AudioStream* s)
{
    return SDL_GetAudioStreamQueued(s) / kFrame * 1000 / kRate;
}

void test_live()
{
    if (!apple_audio_output_wanted()) {
        std::printf("live: skipped (SDL's audio driver is %s)\n", SDL_GetCurrentAudioDriver());
        return;
    }
    SDL_AudioStream* s = make_stream();
    const SDL_AudioSpec spec{SDL_AUDIO_S16LE, 2, kRate};
    std::string err;
    std::unique_ptr<AppleAudioOutput> o = AppleAudioOutput::open(s, spec, &err);
    if (!o) {
        std::printf("live: skipped (%s)\n", err.c_str());
        SDL_DestroyAudioStream(s);
        return;
    }
    std::printf("live: delay %u frames at %u Hz\n", o->delay_frames(), o->device_rate());
    CHECK(o->device_rate() > 0);
    CHECK(o->delay_frames() > 0);
    std::vector<uint8_t> silence(kRate / 2 * kFrame, 0);  // 500 ms
    SDL_PutAudioStreamData(s, silence.data(), static_cast<int>(silence.size()));
    // opened paused: nothing taken
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(queued_ms(s) == 500);
    o->resume();
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const int played = 500 - queued_ms(s);
    const int ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    std::printf("live: %d ms taken in %d ms\n", played, ms);
    CHECK(played > ms - 100 && played < ms + 100);  // the real rate, give or take a device buffer
    o->pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // a cycle that had begun
    const int left = queued_ms(s);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(queued_ms(s) == left);
    o.reset();
    SDL_DestroyAudioStream(s);
}

}  // namespace

int main()
{
    CHECK(SDL_Init(SDL_INIT_AUDIO));
    test_fill();
    test_live();
    SDL_Quit();
    return test::result();
}
