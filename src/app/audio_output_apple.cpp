// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/audio_output_apple.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <SDL3/SDL.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

namespace urdpc {

int fill_from_stream(SDL_AudioStream* stream, bool paused, void* dst, int bytes)
{
    int got = 0;
    if (!paused && bytes > 0) {
        got = SDL_GetAudioStreamData(stream, dst, bytes);
        if (got < 0)
            got = 0;
    }
    if (got < bytes)
        std::memset(static_cast<uint8_t*>(dst) + got, 0, static_cast<size_t>(bytes - got));
    return got;
}

namespace {

// URDPC_AB_AUDIO_DEVICE=<part of a device's name>: that output device, not
// the default one (A/B: a loopback device no other app plays into, to
// record exactly what the client plays); 0 if none has output
AudioObjectID ab_output_device(const char* want)
{
    AudioObjectPropertyAddress a{kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
                                 kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, nullptr, &size) != noErr)
        return 0;
    std::vector<AudioObjectID> ids(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, ids.data()) != noErr)
        return 0;
    for (const AudioObjectID id : ids) {
        AudioObjectPropertyAddress streams{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
                                           kAudioObjectPropertyElementMain};
        UInt32 n = 0;
        if (AudioObjectGetPropertyDataSize(id, &streams, 0, nullptr, &n) != noErr || n == 0)
            continue;
        AudioObjectPropertyAddress name{kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain};
        CFStringRef cf = nullptr;
        UInt32 cs = sizeof cf;
        if (AudioObjectGetPropertyData(id, &name, 0, nullptr, &cs, &cf) != noErr || !cf)
            continue;
        char buf[256] = {};
        CFStringGetCString(cf, buf, sizeof buf, kCFStringEncodingUTF8);
        CFRelease(cf);
        if (std::strstr(buf, want))
            return id;
    }
    return 0;
}

}  // namespace

bool apple_audio_output_wanted()
{
    if (const char* e = std::getenv("URDPC_AUDIO_OUTPUT"); e && std::string_view(e) == "sdl")
        return false;
    const char* d = SDL_GetCurrentAudioDriver();
    return d && std::string_view(d) == "coreaudio";
}

namespace {

template <typename T>
bool device_property(AudioObjectID dev, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, T* out)
{
    AudioObjectPropertyAddress a{sel, scope, kAudioObjectPropertyElementMain};
    UInt32 size = sizeof(T);
    return AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, out) == noErr;
}

class Output final : public AppleAudioOutput
{
public:
    explicit Output(SDL_AudioStream* s) : stream_(s) {}
    ~Output() override
    {
        for (const AudioObjectPropertyAddress& a : watched_)
            AudioObjectRemovePropertyListener(watched_object(a), &a, &on_change, this);
        if (unit_) {
            AudioOutputUnitStop(unit_);
            AudioUnitUninitialize(unit_);
            AudioComponentInstanceDispose(unit_);
        }
    }

    bool init(const SDL_AudioSpec& spec, std::string* err)
    {
        AudioObjectID device = 0;
        if (const char* want = std::getenv("URDPC_AB_AUDIO_DEVICE"); want && *want) {
            device = ab_output_device(want);
            if (!device) {
                *err = std::string("no output device named like ") + want;
                return false;
            }
        }
        AudioComponentDescription d{kAudioUnitType_Output, device ? kAudioUnitSubType_HALOutput : kAudioUnitSubType_DefaultOutput,
                                    kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent c = AudioComponentFindNext(nullptr, &d);
        if (!c || AudioComponentInstanceNew(c, &unit_) != noErr) {
            unit_ = nullptr;
            *err = "no default output unit";
            return false;
        }
        if (device && AudioUnitSetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0,
                                           &device, sizeof device) != noErr) {
            *err = "the output unit does not take the device";
            return false;
        }
        AudioStreamBasicDescription f{};
        f.mSampleRate = spec.freq;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mChannelsPerFrame = static_cast<UInt32>(spec.channels);
        f.mFramesPerPacket = 1;
        f.mBitsPerChannel = SDL_AUDIO_BITSIZE(spec.format);
        f.mFormatFlags = kLinearPCMFormatFlagIsPacked;
        if (SDL_AUDIO_ISFLOAT(spec.format))
            f.mFormatFlags |= kLinearPCMFormatFlagIsFloat;
        else if (SDL_AUDIO_ISSIGNED(spec.format))
            f.mFormatFlags |= kLinearPCMFormatFlagIsSignedInteger;
        if (SDL_AUDIO_ISBIGENDIAN(spec.format))
            f.mFormatFlags |= kLinearPCMFormatFlagIsBigEndian;
        f.mBytesPerFrame = f.mBytesPerPacket = f.mBitsPerChannel / 8 * f.mChannelsPerFrame;
        AURenderCallbackStruct cb{render, this};
        if (AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f) ||
            AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb,
                                 sizeof cb) ||
            AudioUnitInitialize(unit_) != noErr) {
            *err = "the output unit takes no such format";
            return false;
        }
        measure_delay();
        watch(device != 0);
        last_render_ms_.store(now_ms(), std::memory_order_relaxed);
        // running from now on: paused it plays silence, as SDL's paused device does
        if (AudioOutputUnitStart(unit_) != noErr) {
            *err = "the output unit does not start";
            return false;
        }
        return true;
    }

    void resume() override { paused_.store(false, std::memory_order_release); }
    void pause() override { paused_.store(true, std::memory_order_release); }
    uint32_t delay_frames() const override { return delay_frames_; }
    uint32_t device_rate() const override { return rate_; }
    uint64_t gaps() const override { return gaps_.load(std::memory_order_relaxed); }
    bool stale() const override
    {
        return changed_.load(std::memory_order_acquire) ||
               now_ms() - last_render_ms_.load(std::memory_order_relaxed) > kRenderSilentMs;
    }
    void stop_for_test() override { AudioOutputUnitStop(unit_); }

private:
    static OSStatus render(void* ctx, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32,
                           AudioBufferList* list)
    {
        auto* o = static_cast<Output*>(ctx);
        o->last_render_ms_.store(now_ms(), std::memory_order_relaxed);
        const bool paused = o->paused_.load(std::memory_order_acquire);
        for (UInt32 i = 0; i < list->mNumberBuffers; ++i) {
            AudioBuffer& b = list->mBuffers[i];
            const int got = fill_from_stream(o->stream_, paused, b.mData, static_cast<int>(b.mDataByteSize));
            if (got > 0 && got < static_cast<int>(b.mDataByteSize))
                o->gaps_.fetch_add(1, std::memory_order_relaxed);
        }
        return noErr;
    }

    static uint64_t now_ms()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    static OSStatus on_change(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* ctx)
    {
        static_cast<Output*>(ctx)->changed_.store(true, std::memory_order_release);
        return noErr;
    }

    AudioObjectID watched_object(const AudioObjectPropertyAddress& a) const
    {
        return a.mSelector == kAudioDevicePropertyDeviceIsAlive ||
                       a.mSelector == kAudioDevicePropertyNominalSampleRate
                   ? device_
                   : kAudioObjectSystemObject;
    }

    // what makes the unit stale: the daemon restarted; the device it plays
    // to died or changed its rate; the default device changed (unless one
    // was asked for by name)
    void watch(bool named_device)
    {
        std::vector<AudioObjectPropertyAddress> want{
            {kAudioHardwarePropertyServiceRestarted, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
        if (!named_device)
            want.push_back({kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                            kAudioObjectPropertyElementMain});
        if (device_) {
            want.push_back(
                {kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain});
            want.push_back({kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
                            kAudioObjectPropertyElementMain});
        }
        for (const AudioObjectPropertyAddress& a : want)
            if (AudioObjectAddPropertyListener(watched_object(a), &a, &on_change, this) == noErr)
                watched_.push_back(a);
    }

    void measure_delay()
    {
        AudioObjectID dev = 0;
        UInt32 size = sizeof dev;
        if (AudioUnitGetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev,
                                 &size) != noErr)
            return;
        device_ = dev;
        Float64 rate = 0;
        UInt32 buffer = 0, latency = 0, safety = 0;
        device_property(dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &rate);
        device_property(dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, &buffer);
        device_property(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, &latency);
        device_property(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput, &safety);
        // the first output stream's own latency
        uint32_t stream_latency = 0;
        AudioObjectPropertyAddress a{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain};
        AudioStreamID streams[8];
        UInt32 ss = sizeof streams;
        if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &ss, streams) == noErr && ss >= sizeof(AudioStreamID)) {
            UInt32 l = 0;
            if (device_property(streams[0], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal, &l))
                stream_latency = l;
        }
        rate_ = rate > 0 ? static_cast<uint32_t>(rate) : 0;
        // the unit's own (its converter when the rates differ), in seconds
        Float64 unit_latency = 0;
        size = sizeof unit_latency;
        AudioUnitGetProperty(unit_, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &unit_latency, &size);
        // what is rendered now plays in the next I/O cycle: one buffer, then the device's latencies
        delay_frames_ = buffer + latency + safety + stream_latency + static_cast<uint32_t>(unit_latency * rate);
    }

    SDL_AudioStream* stream_;
    AudioUnit unit_ = nullptr;
    std::atomic<uint64_t> gaps_{0};
    std::atomic<uint64_t> last_render_ms_{0};
    std::atomic<bool> changed_{false};
    AudioObjectID device_ = 0;
    std::vector<AudioObjectPropertyAddress> watched_;
    std::atomic<bool> paused_{true};
    uint32_t delay_frames_ = 0;
    uint32_t rate_ = 0;
};

}  // namespace

std::unique_ptr<AppleAudioOutput> AppleAudioOutput::open(SDL_AudioStream* stream, const SDL_AudioSpec& spec,
                                                         std::string* err)
{
    auto o = std::make_unique<Output>(stream);
    if (!o->init(spec, err))
        return nullptr;
    return o;
}

}  // namespace urdpc
