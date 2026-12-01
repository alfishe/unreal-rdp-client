// SPDX-License-Identifier: GPL-3.0-or-later
// The same decoders as unreal-rdp's src/audio/audio_codec_ext.cpp.
#include "proto/audio_codec_ext.h"

#if URDPC_AAC  // built with FDK AAC (URDPC_FDK_AAC)
#include <aacdecoder_lib.h>
#endif
#include <opus.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include <minimp3.h>

namespace urdpc::ext {

namespace {

#if URDPC_AAC
constexpr uint32_t kAacRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000};

int aac_rate_index(uint32_t rate)
{
    for (size_t i = 0; i < std::size(kAacRates); i++)
        if (kAacRates[i] == rate)
            return static_cast<int>(i);
    return -1;
}

// ---- AAC-LC ----

class AacDecoder : public Decoder
{
public:
    ~AacDecoder() override
    {
        if (h_)
            aacDecoder_Close(h_);
    }
    bool open(uint32_t rate, uint16_t channels)
    {
        const int sfi = aac_rate_index(rate);
        if (sfi < 0 || channels < 1 || channels > 2)
            return false;
        h_ = aacDecoder_Open(TT_MP4_RAW, 1);
        if (!h_)
            return false;
        // its output limiter looks 1744 frames (36 ms) ahead: delay for
        // nothing, the encoder's input was 16-bit PCM that did not clip
        if (aacDecoder_SetParam(h_, AAC_PCM_LIMITER_ENABLE, 0) != AAC_DEC_OK)
            return false;
        // AudioSpecificConfig: AAC-LC, the rate's index, the channels
        UCHAR asc[2] = {static_cast<UCHAR>((AOT_AAC_LC << 3) | (sfi >> 1)),
                        static_cast<UCHAR>(((sfi & 1) << 7) | (channels << 3))};
        UCHAR* conf[] = {asc};
        UINT conf_size[] = {2};
        channels_ = channels;
        pcm_.resize(2048u * 8);
        return aacDecoder_ConfigRaw(h_, conf, conf_size) == AAC_DEC_OK;
    }
    bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out) override
    {
        UCHAR* in[] = {const_cast<UCHAR*>(data)};
        const UINT in_size[] = {static_cast<UINT>(size)};
        UINT left = in_size[0];
        if (aacDecoder_Fill(h_, in, in_size, &left) != AAC_DEC_OK)
            return false;
        for (;;) {
            const AAC_DECODER_ERROR e =
                aacDecoder_DecodeFrame(h_, pcm_.data(), static_cast<INT>(pcm_.size()), 0);
            if (e == AAC_DEC_NOT_ENOUGH_BITS)
                return true;
            if (e != AAC_DEC_OK)
                return false;
            const CStreamInfo* info = aacDecoder_GetStreamInfo(h_);
            if (!info || info->numChannels != channels_)
                return false;
            delay_ = info->outputDelay;  // 1024 for AAC-LC (the MDCT overlap)
            out->insert(out->end(), pcm_.begin(), pcm_.begin() + info->frameSize * info->numChannels);
        }
    }

private:
    HANDLE_AACDECODER h_ = nullptr;
    int channels_ = 0;
    std::vector<INT_PCM> pcm_;
};

#endif  // URDPC_AAC

// ---- MP3 ----

// every layer III decoder's synthesis filter bank
constexpr uint32_t kMp3DecoderDelay = 529;

class Mp3Decoder : public Decoder
{
public:
    explicit Mp3Decoder(uint16_t channels) : channels_(channels)
    {
        mp3dec_init(&dec_);
        delay_ = kMp3DecoderDelay;
    }
    bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out) override
    {
        // whole frames, one or more
        size_t at = 0;
        while (at < size) {
            mp3dec_frame_info_t info{};
            int n = mp3dec_decode_frame(&dec_, data + at, static_cast<int>(size - at), pcm_, &info);
            if (info.frame_bytes == 0 && !synced_) {
                // minimp3 takes the first header of a stream only with the
                // next frame's after it; the first packet alone would wait
                // a packet (and shift the time of the rest): show it the
                // frame twice, keep the first
                twice_.assign(data + at, data + size);
                twice_.insert(twice_.end(), data + at, data + size);
                n = mp3dec_decode_frame(&dec_, twice_.data(), static_cast<int>(twice_.size()), pcm_, &info);
                if (info.frame_bytes > static_cast<int>(size - at))
                    return false;
            }
            if (info.frame_bytes == 0)
                return at > 0;  // no frame in the rest
            synced_ = true;
            at += static_cast<size_t>(info.frame_bytes);
            if (n > 0) {
                if (info.channels != channels_)
                    return false;
                out->insert(out->end(), pcm_, pcm_ + static_cast<size_t>(n) * info.channels);
            }
        }
        return true;
    }

private:
    mp3dec_t dec_{};
    uint16_t channels_;
    bool synced_ = false;
    std::vector<uint8_t> twice_;
    int16_t pcm_[MINIMP3_MAX_SAMPLES_PER_FRAME];
};

// ---- Opus ----

class OpusDecoderImpl : public Decoder
{
public:
    ~OpusDecoderImpl() override
    {
        if (d_)
            opus_decoder_destroy(d_);
    }
    bool open(uint32_t rate, uint16_t channels)
    {
        int err = 0;
        d_ = opus_decoder_create(static_cast<opus_int32>(rate), channels, &err);
        channels_ = channels;
        pcm_.resize(5760u * channels);  // 120 ms at 48 kHz, the longest packet
        return err == OPUS_OK && d_;
    }
    bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out) override
    {
        const int n = opus_decode(d_, data, static_cast<opus_int32>(size), pcm_.data(), 5760, 0);
        if (n < 0)
            return false;
        out->insert(out->end(), pcm_.begin(), pcm_.begin() + static_cast<size_t>(n) * channels_);
        return true;
    }

private:
    OpusDecoder* d_ = nullptr;
    uint16_t channels_ = 0;
    std::vector<int16_t> pcm_;
};

}  // namespace

bool rate_ok(Codec c, uint32_t rate)
{
    switch (c) {
    case Codec::Aac:
#if URDPC_AAC
        return aac_rate_index(rate) >= 0;
#else
        return false;  // built without FDK AAC
#endif

    case Codec::Mp3: return rate == 32000 || rate == 44100 || rate == 48000;
    case Codec::Opus: return rate == 8000 || rate == 12000 || rate == 16000 || rate == 24000 || rate == 48000;
    }
    return false;
}

std::unique_ptr<Decoder> make_decoder(Codec c, uint32_t rate, uint16_t channels)
{
    if (channels < 1 || channels > 2 || !rate_ok(c, rate))
        return nullptr;
    switch (c) {
#if URDPC_AAC
    case Codec::Aac: {
        auto d = std::make_unique<AacDecoder>();
        return d->open(rate, channels) ? std::move(d) : nullptr;
    }
#else
    case Codec::Aac: return nullptr;
#endif
    case Codec::Mp3: return std::make_unique<Mp3Decoder>(channels);
    case Codec::Opus: {
        auto d = std::make_unique<OpusDecoderImpl>();
        return d->open(rate, channels) ? std::move(d) : nullptr;
    }
    }
    return nullptr;
}

}  // namespace urdpc::ext
