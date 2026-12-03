// SPDX-License-Identifier: GPL-3.0-or-later
// Plays the server's sound on the default output device (SDL3), and tells
// which server time is heard now, for pictures in step with it.
//
// Sound comes in blocks of 10 ms or so, unevenly over the network; a
// cushion (prebuffer) is collected before playing starts, again after the
// sound stopped and the queue ran dry. More than the drop threshold queued
// (a burst from the network or the server's sound graph): new blocks are
// dropped (counted) until the queue is back at the cushion, so the sound's
// delay stays near the cushion instead of keeping whatever a burst left.
//
// The threshold is `max_ms` while the sound comes evenly and follows how
// unevenly it comes (ArrivalJitter: the cushion and the arrival spread's
// 99th percentile over 10 s, plus 10 ms) up to `max_cap_ms`: a fixed 60 ms
// cut the bursts of a client whose network thread was held up (4K video,
// 2026-11-28: 100 blocks dropped in 2 min, heard as stutter) while the queue
// they left would have played out on its own. The bursts' sound stays only
// until the drift correction takes it back (seconds); even sound keeps the
// threshold, and so the delay, where it was. With drift
// correction on (urdpc: always), the playback speed follows the queue's
// length by up to +-0.5 %: client and server clocks differ by a few
// hundred ppm, which otherwise slowly grows or drains the queue, and what a
// burst under max_ms left (sound behind the pictures) goes in seconds,
// unheard.
#pragma once

#include <SDL3/SDL_audio.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

#include "app/arrival_jitter.h"
#include "app/av_sync.h"
#include "proto/rdpsnd.h"

namespace urdpc {

class AppleAudioOutput;

struct AudioSettings
{
    uint32_t prebuffer_ms = 40;
    uint32_t max_ms = 100;
    // the threshold follows the arrival spread up to this; 0: max_ms always
    uint32_t max_cap_ms = 0;
    bool drc = false;
    uint32_t drc_target_ms = 40;
    // added to the measured output delay (Bluetooth, external DACs)
    int32_t extra_latency_ms = 0;
};

struct AudioStats
{
    uint64_t blocks = 0;
    uint64_t dropped_blocks = 0;  // over max_ms, until back at the cushion
    uint64_t underruns = 0;       // the queue ran dry while sound came
    uint64_t gaps = 0;            // the output took more than was queued (silence in between)
    uint64_t reopens = 0;         // macOS: the output unit made again (daemon restart, device change)
    uint64_t crossfades = 0;      // blocks after a drop faded in (crossfade_s16)
    uint32_t queued_ms = 0;
    uint32_t device_ms = 0;
    double ratio = 1.0;
    uint32_t spread_ms = 0;     // the sound's arrival spread (ArrivalJitter)
    uint32_t threshold_ms = 0;  // the drop threshold it gave
};

// The queue right after a block of block_ms was put, for a cushion (the
// prebuffer, the drift correction's target) of cushion_ms: the cushion, but
// with the queue's low point, just before the next block, at least half of
// it above empty. Blocks as long as the cushion or longer (xrdp: 2048
// frames, 46 ms, against 40) otherwise drained the queue before the next
// one came, and the output played a short silence every few blocks, heard
// as rhythmic clicks (2026-12-02). Blocks of 10 ms or so: the cushion. The
// low point is kept above how late blocks come (spread_ms, ArrivalJitter's):
// a Windows block 59 ms late emptied a queue kept 20 ms above empty, and
// with sound in 50 ms bursts a queue kept at block + spread ran dry.
inline uint32_t cushion_after(uint32_t block_ms, uint32_t cushion_ms, uint32_t spread_ms = 0)
{
    return std::max(cushion_ms, block_ms + cushion_ms / 2 + spread_ms);
}

// The drift correction's playback speed, from the queue's length right
// after a block was put: a little faster when longer than cushion_after,
// slower when shorter
// A block dropped (the queue too long) left the queued sound and the next
// block meeting with a step between them: a click (Windows: at the start of
// each sound, its first second sent ahead, 2026-12-02). The dropped block
// went on from the queue without one: the next block's start fades over
// from it (`from`: the dropped block's start; 16-bit samples, `channels`
// interleaved), over as many frames as both have up to `frames`.
inline void crossfade_s16(const uint8_t* from, size_t from_bytes, uint8_t* into, size_t into_bytes, uint32_t channels,
                          uint32_t frames)
{
    const size_t frame_bytes = size_t{2} * channels;
    if (!channels || !frames)
        return;
    const size_t n = std::min<size_t>({frames, from_bytes / frame_bytes, into_bytes / frame_bytes});
    for (size_t f = 0; f < n; f++) {
        const float w = static_cast<float>(f + 1) / static_cast<float>(n + 1);  // 0 -> 1: from the dropped to the next
        for (uint32_t c = 0; c < channels; c++) {
            const size_t at = f * frame_bytes + size_t{2} * c;
            const auto a = static_cast<int16_t>(from[at] | (from[at + 1] << 8));
            const auto b = static_cast<int16_t>(into[at] | (into[at + 1] << 8));
            const auto v = static_cast<int16_t>(std::lround(a * (1.0f - w) + b * w));
            into[at] = static_cast<uint8_t>(v & 0xFF);
            into[at + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        }
    }
}

inline double drc_ratio(uint32_t after_ms, uint32_t block_ms, uint32_t target_ms, uint32_t spread_ms = 0)
{
    const double err =
        static_cast<double>(after_ms) - static_cast<double>(cushion_after(block_ms, target_ms, spread_ms));
    return std::clamp(1.0 + err * 0.0001, 0.995, 1.005);
}

class AudioPlayer
{
public:
    explicit AudioPlayer(AudioSettings s);
    ~AudioPlayer();

    // I/O thread: a block to play; returns ms until it will have been played
    uint32_t play(const SoundBlock& b);
    uint32_t play(const SoundBlock& b, uint64_t now_ms);  // when it came: SDL_GetTicks()
    void stream_closed();
    // UI thread: the server time heard now (ms of day)
    std::optional<uint32_t> clock(uint64_t now_ms);
    AudioStats stats();
    // tests (macOS): the output unit stops as on a coreaudiod restart
    void stop_output_for_test();

private:
    bool open(const AudioFormat& f);  // with mx_ held
    void close();                     // with mx_ held
    uint64_t waiting_frames();        // with mx_ held
    void pause_output();              // with mx_ held
    void resume_output();             // with mx_ held

    AudioSettings s_;
    std::mutex mx_;
    SDL_AudioStream* stream_ = nullptr;
    // macOS: the stream feeds an output AudioUnit instead of SDL's device
    std::unique_ptr<AppleAudioOutput> apple_;
    SDL_AudioSpec apple_spec_{};      // what the unit takes (the stream's output)
    bool apple_lost_ = false;         // the unit went stale and could not be made again yet
    uint64_t apple_retry_ms_ = 0;
    void keep_apple_output(uint64_t now_ms);  // with mx_ held
    // SDL's device: asked for more than was queued (sdl_get, `gaps`)
    std::atomic<uint64_t> sdl_gaps_{0};
    static void SDLCALL sdl_get(void* self, SDL_AudioStream* stream, int additional, int total);
    AudioFormat format_;
    uint32_t device_delay_frames_ = 0;  // taken from the stream to heard, at the device's rate
    uint32_t device_rate_ = 0;
    bool started_ = false;
    bool catching_up_ = false;  // over the threshold: dropping until at the cushion
    Bytes fade_from_;           // the start of the first block dropped since the last one played (crossfade_s16)
    Bytes faded_;               // the next block, faded in
    ArrivalJitter arrivals_;
    uint32_t threshold_ms();  // with mx_ held
    bool failed_ = false;
    AudioClock clock_;
    AudioStats st_;
};

}  // namespace urdpc
