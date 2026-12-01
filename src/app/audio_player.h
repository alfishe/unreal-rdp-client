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
    uint32_t queued_ms = 0;
    uint32_t device_ms = 0;
    double ratio = 1.0;
    uint32_t spread_ms = 0;     // the sound's arrival spread (ArrivalJitter)
    uint32_t threshold_ms = 0;  // the drop threshold it gave
};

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
    AudioFormat format_;
    uint32_t device_delay_frames_ = 0;  // taken from the stream to heard, at the device's rate
    uint32_t device_rate_ = 0;
    bool started_ = false;
    bool catching_up_ = false;  // over the threshold: dropping until at the cushion
    ArrivalJitter arrivals_;
    uint32_t threshold_ms();  // with mx_ held
    bool failed_ = false;
    AudioClock clock_;
    AudioStats st_;
};

}  // namespace urdpc
