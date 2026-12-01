// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/audio_output_apple.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <SDL3/SDL.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>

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
        if (unit_) {
            AudioOutputUnitStop(unit_);
            AudioUnitUninitialize(unit_);
            AudioComponentInstanceDispose(unit_);
        }
    }

    bool init(const SDL_AudioSpec& spec, std::string* err)
    {
        AudioComponentDescription d{kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput,
                                    kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent c = AudioComponentFindNext(nullptr, &d);
        if (!c || AudioComponentInstanceNew(c, &unit_) != noErr) {
            unit_ = nullptr;
            *err = "no default output unit";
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

private:
    static OSStatus render(void* ctx, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32,
                           AudioBufferList* list)
    {
        auto* o = static_cast<Output*>(ctx);
        const bool paused = o->paused_.load(std::memory_order_acquire);
        for (UInt32 i = 0; i < list->mNumberBuffers; ++i) {
            AudioBuffer& b = list->mBuffers[i];
            fill_from_stream(o->stream_, paused, b.mData, static_cast<int>(b.mDataByteSize));
        }
        return noErr;
    }

    void measure_delay()
    {
        AudioObjectID dev = 0;
        UInt32 size = sizeof dev;
        if (AudioUnitGetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev,
                                 &size) != noErr)
            return;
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
