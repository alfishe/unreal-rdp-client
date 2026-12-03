// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/audio_player.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <string>

#include "app/audio_output_apple.h"  // declarations only; defined on macOS

namespace urdpc {

AudioPlayer::AudioPlayer(AudioSettings s) : s_(s) {}

AudioPlayer::~AudioPlayer()
{
    close();
}

void AudioPlayer::close()
{
#ifdef __APPLE__
    apple_.reset();  // the unit stops before its stream goes
#endif
    if (stream_)
        SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
}

void AudioPlayer::pause_output()
{
#ifdef __APPLE__
    if (apple_) {
        apple_->pause();
        return;
    }
#endif
    SDL_PauseAudioStreamDevice(stream_);
}

void AudioPlayer::resume_output()
{
#ifdef __APPLE__
    if (apple_) {
        apple_->resume();
        return;
    }
#endif
    SDL_ResumeAudioStreamDevice(stream_);
}

bool AudioPlayer::open(const AudioFormat& f)
{
    close();
    clock_.reset();
    arrivals_.reset();
    started_ = false;
    catching_up_ = false;
    fade_from_.clear();
    SDL_AudioSpec spec{};
    spec.format = f.bits == 8 ? SDL_AUDIO_U8 : SDL_AUDIO_S16LE;
    spec.channels = f.channels;
    spec.freq = static_cast<int>(f.rate);
    const char* output = "SDL";
#ifdef __APPLE__
    if (apple_audio_output_wanted()) {
        // the unit gets 16 bit samples at the server's rate, as SDL's AudioQueue did
        SDL_AudioSpec out = spec;
        out.format = SDL_AUDIO_S16LE;
        stream_ = SDL_CreateAudioStream(&spec, &out);
        std::string err;
        if (stream_)
            apple_ = AppleAudioOutput::open(stream_, out, &err);
        apple_spec_ = out;
        apple_lost_ = false;
        if (apple_) {
            device_delay_frames_ = apple_->delay_frames();
            device_rate_ = std::max(apple_->device_rate(), 1u);
            output = "AudioUnit";
        } else {
            std::fprintf(stderr, "urdpc: sound: AudioUnit output: %s; SDL's instead\n", err.c_str());
            close();
        }
    }
#endif
    if (!stream_) {
        stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (!stream_) {
            std::fprintf(stderr, "urdpc: sound: cannot open the output: %s\n", SDL_GetError());
            failed_ = true;
            return false;
        }
        SDL_SetAudioStreamGetCallback(stream_, &AudioPlayer::sdl_get, this);
        SDL_AudioSpec dev{};
        int frames = 0;
        if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream_), &dev, &frames)) {
            // the device's buffer: one being played, one being filled
            device_delay_frames_ = 2 * static_cast<uint32_t>(std::max(frames, 0));
            device_rate_ = static_cast<uint32_t>(std::max(dev.freq, 1));
        }
    }
    format_ = f;
    std::fprintf(stderr, "urdpc: sound: %u Hz, %u channels, %u bits; %s output, delay %u frames at %u Hz\n",
                 f.rate, f.channels, f.bits, output, device_delay_frames_, device_rate_);
    return true;
}

// The device takes what is queued; asked for more while some was there:
// it plays that and silence after it, a gap (as AppleAudioOutput counts).
// Over 2 frames short: the resampler's estimate (SDL_GetResamplerInputFrames)
// can ask a frame more than it takes.
void SDLCALL AudioPlayer::sdl_get(void* self, SDL_AudioStream* stream, int additional, int total)
{
    auto* p = static_cast<AudioPlayer*>(self);
    const int frame = std::max<int>(p->format_.block_align, 1);
    if (additional > 2 * frame && additional < total && SDL_GetAudioStreamAvailable(stream) > 0)
        p->sdl_gaps_.fetch_add(1, std::memory_order_relaxed);
}

// macOS: a unit that went stale (coreaudiod restarted, the default device
// changed or died, renders stopped) plays nothing again by itself; made
// again on the same stream, the queue kept. Until the daemon is back it
// fails: tried again every 500 ms. Before (2026-12-02) a session stayed
// silent after a restart of coreaudiod and Background Music.
void AudioPlayer::keep_apple_output(uint64_t now_ms)
{
#ifdef __APPLE__
    const bool stale = apple_ && apple_->stale();
    if (!stale && !(apple_lost_ && now_ms >= apple_retry_ms_))
        return;
    apple_.reset();
    std::string err;
    apple_ = AppleAudioOutput::open(stream_, apple_spec_, &err);
    if (!apple_) {
        if (!apple_lost_)
            std::fprintf(stderr, "urdpc: sound: the output went away, making it again: %s\n", err.c_str());
        apple_lost_ = true;
        apple_retry_ms_ = now_ms + 500;
        return;
    }
    apple_lost_ = false;
    st_.reopens++;
    device_delay_frames_ = apple_->delay_frames();
    device_rate_ = std::max(apple_->device_rate(), 1u);
    if (started_)
        apple_->resume();
    std::fprintf(stderr, "urdpc: sound: output made again (%s), delay %u frames at %u Hz\n",
                 stale ? "the device or the daemon changed" : "the daemon is back", device_delay_frames_,
                 device_rate_);
#else
    (void)now_ms;
#endif
}

void AudioPlayer::stop_output_for_test()
{
#ifdef __APPLE__
    std::lock_guard lk(mx_);
    if (apple_)
        apple_->stop_for_test();
#endif
}

uint64_t AudioPlayer::waiting_frames()
{
    const int bytes = SDL_GetAudioStreamQueued(stream_);
    const uint64_t queued = bytes > 0 ? static_cast<uint64_t>(bytes) / format_.block_align : 0;
    const uint64_t device = device_rate_ ? uint64_t{device_delay_frames_} * format_.rate / device_rate_ : 0;
    const int64_t extra = static_cast<int64_t>(s_.extra_latency_ms) * format_.rate / 1000;
    const int64_t w = static_cast<int64_t>(queued + (started_ ? device : 0)) + (started_ ? extra : 0);
    return static_cast<uint64_t>(std::max<int64_t>(w, 0));
}

uint32_t AudioPlayer::threshold_ms()
{
    if (!s_.max_cap_ms)
        return s_.max_ms;
    const uint32_t wanted = s_.prebuffer_ms + arrivals_.max_spread_ms() + 10;
    return std::clamp(wanted, s_.max_ms, std::max(s_.max_ms, s_.max_cap_ms));
}

uint32_t AudioPlayer::play(const SoundBlock& b)
{
    return play(b, SDL_GetTicks());
}

uint32_t AudioPlayer::play(const SoundBlock& b, uint64_t now_ms)
{
    std::lock_guard lk(mx_);
    if (failed_ || !b.format || b.data.empty())
        return 0;
    if (!stream_ || !(format_ == *b.format)) {
        if (!open(*b.format))
            return 0;
    }
    keep_apple_output(now_ms);
    st_.blocks++;
    const uint32_t rate = format_.rate;
    const uint32_t frames = static_cast<uint32_t>(b.data.size() / format_.block_align);
    const int queued_bytes = SDL_GetAudioStreamQueued(stream_);
    const uint32_t queued_ms =
        queued_bytes > 0 ? static_cast<uint32_t>(uint64_t{1000} * static_cast<uint64_t>(queued_bytes) /
                                                 format_.block_align / rate)
                         : 0;
    arrivals_.arrived(now_ms, uint64_t{1'000'000} * frames / rate);
    // dropped back to the low point of a queue of long blocks, not to the
    // cushion (cushion_after): Windows' 186 ms blocks were all dropped
    // before playing ever started (2026-12-02)
    const uint32_t block_ms = frames * 1000 / rate;
    const uint32_t spread = arrivals_.spread_ms();
    const uint32_t cushion = cushion_after(block_ms, s_.prebuffer_ms, spread);
    if (queued_ms > threshold_ms())
        catching_up_ = true;
    const uint32_t fade_frames = rate / 200;  // 5 ms
    if (catching_up_ && queued_ms > cushion) {
        st_.dropped_blocks++;
        // the queue goes on into this one: the next fades over from it
        if (fade_from_.empty() && format_.bits == 16)
            fade_from_.assign(b.data.begin(),
                              b.data.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(
                                  b.data.size(), size_t{fade_frames} * format_.block_align)));
        return static_cast<uint32_t>(waiting_frames() * 1000 / rate);
    }
    catching_up_ = false;
    if (started_ && queued_ms == 0) {
        // ran dry (under a ms: what the resampler keeps back when the ratio
        // is not 1, never played on its own; 2026-12-02): collect a cushion
        // again before going on
        st_.underruns++;
        pause_output();
        started_ = false;
        clock_.reset();
    }
    const uint8_t* put = b.data.data();
    if (!fade_from_.empty()) {
        faded_.assign(b.data.begin(), b.data.end());
        crossfade_s16(fade_from_.data(), fade_from_.size(), faded_.data(), faded_.size(), format_.channels,
                      fade_frames);
        fade_from_.clear();
        st_.crossfades++;
        put = faded_.data();
    }
    if (!SDL_PutAudioStreamData(stream_, put, static_cast<int>(b.data.size())))
        return 0;
    clock_.queued(b.audio_timestamp, frames, rate);
    const uint32_t after_ms = queued_ms + frames * 1000 / rate;
    if (!started_ && after_ms >= cushion) {
        resume_output();
        started_ = true;
    }
    if (s_.drc && started_) {
        // a little faster when the queue is long, slower when short
        const double ratio = drc_ratio(after_ms, block_ms, s_.drc_target_ms, spread);
        SDL_SetAudioStreamFrequencyRatio(stream_, static_cast<float>(ratio));
        st_.ratio = ratio;
    }
    return static_cast<uint32_t>(waiting_frames() * 1000 / rate);
}

void AudioPlayer::stream_closed()
{
    std::lock_guard lk(mx_);
    // what is queued still plays; afterwards the clock is unknown until
    // the next sound
}

std::optional<uint32_t> AudioPlayer::clock(uint64_t now_ms)
{
    std::lock_guard lk(mx_);
    // not playing, or played out (the sound stopped): pictures need not
    // wait for anything
    if (!stream_ || !started_ ||
        SDL_GetAudioStreamQueued(stream_) < static_cast<int>(format_.rate / 1000 * format_.block_align))
        return std::nullopt;
    clock_.observe(now_ms, waiting_frames());
    return clock_.now(now_ms);
}

AudioStats AudioPlayer::stats()
{
    std::lock_guard lk(mx_);
    AudioStats s = st_;
    if (stream_) {
        const int q = SDL_GetAudioStreamQueued(stream_);
        s.queued_ms = q > 0 ? static_cast<uint32_t>(uint64_t{1000} * static_cast<uint64_t>(q) / format_.block_align /
                                                    format_.rate)
                            : 0;
        s.device_ms = device_rate_ ? device_delay_frames_ * 1000 / device_rate_ : 0;
        s.gaps = sdl_gaps_.load(std::memory_order_relaxed);
#ifdef __APPLE__
        if (apple_)
            s.gaps = apple_->gaps();
#endif
    }
    s.spread_ms = arrivals_.spread_ms();
    s.threshold_ms = threshold_ms();
    return s;
}

}  // namespace urdpc
