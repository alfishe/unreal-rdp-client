// SPDX-License-Identifier: GPL-3.0-or-later
// macOS: the default output device through an output AudioUnit, fed from an
// SDL_AudioStream that is bound to no SDL device. SDL's own CoreAudio output
// goes through an AudioQueue, which runs a converter thread of its own: the
// same silence at 44.1 kHz cost 1.9 % of a core that way and 0.2 % through
// the AudioUnit (M1 Ultra, 2026-12-01). The stream stays the queue,
// converter and resampler (drift correction) it is with SDL's output.
#pragma once

#include <SDL3/SDL_audio.h>

#include <cstdint>
#include <memory>
#include <string>

namespace urdpc {

class AppleAudioOutput
{
public:
    // `spec`: the stream's output side (what the unit gets); not started
    static std::unique_ptr<AppleAudioOutput> open(SDL_AudioStream* stream, const SDL_AudioSpec& spec,
                                                  std::string* err);
    virtual ~AppleAudioOutput() = default;
    // paused: the unit plays silence and takes nothing from the stream
    virtual void resume() = 0;
    virtual void pause() = 0;
    // from a frame taken from the stream to the speaker: the device's buffer,
    // its latency and safety offset, the stream's latency, at the device's rate
    virtual uint32_t delay_frames() const = 0;
    virtual uint32_t device_rate() const = 0;
    // renders that got some sound but less than they took: a silence inside the sound
    virtual uint64_t gaps() const = 0;
    // the unit must be made again: coreaudiod restarted, the default device
    // changed or went away, or the unit stopped rendering (it renders even
    // paused) for longer than kRenderSilentMs
    virtual bool stale() const = 0;
    static constexpr uint64_t kRenderSilentMs = 1000;
    // tests: stop the unit as a dead daemon would (no renders from now on)
    virtual void stop_for_test() = 0;
};

// The render callback's work: `bytes` from the stream into `dst`, silence
// for what it lacks or when paused. Returns the bytes taken from the stream.
int fill_from_stream(SDL_AudioStream* stream, bool paused, void* dst, int bytes);

// SDL's output is replaced (the driver is coreaudio, URDPC_AUDIO_OUTPUT is not "sdl")
bool apple_audio_output_wanted();

}  // namespace urdpc
