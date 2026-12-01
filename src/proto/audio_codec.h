// SPDX-License-Identifier: GPL-3.0-or-later
// Decoding the sound formats of [MS-RDPEA] to 16-bit PCM: G.711 A-law and
// mu-law, IMA (DVI) ADPCM and Microsoft ADPCM (here), AAC-LC, MP3 and Opus
// (vendored libraries, audio_codec_ext.h). PCM itself is played as it
// comes.
//
// IMA ADPCM decodes as the IMA reference and Microsoft's ACM codec do
// (the step added in shifted parts), which is what servers that encode it
// expect; ffmpeg multiplies the step out and differs by an LSB or two.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

struct AudioFormat;

enum class AudioCodec { Pcm, Alaw, Mulaw, ImaAdpcm, MsAdpcm, Aac, Mp3, Opus };

enum : uint16_t {
    kWaveFormatMsAdpcm = 0x0002,
    kWaveFormatAlaw = 0x0006,
    kWaveFormatMulaw = 0x0007,
    kWaveFormatImaAdpcm = 0x0011,
    kWaveFormatMp3 = 0x0055,   // WAVE_FORMAT_MPEGLAYER3
    kWaveFormatOpus = 0x704F,  // FreeRDP's
    kWaveFormatAac = 0xA106,   // WAVE_FORMAT_AAC_MS, as FreeRDP uses it
};

constexpr AudioCodec kAllAudioCodecs[] = {AudioCodec::Pcm,     AudioCodec::Alaw, AudioCodec::Mulaw,
                                          AudioCodec::ImaAdpcm, AudioCodec::MsAdpcm, AudioCodec::Aac,
                                          AudioCodec::Mp3,     AudioCodec::Opus};

namespace ext {
class Decoder;
}

// "pcm", "alaw", "mulaw", "ima-adpcm", "ms-adpcm", "aac", "mp3", "opus"
std::optional<AudioCodec> audio_codec_by_name(std::string_view name);
const char* audio_codec_name(AudioCodec c);
// "pcm,alaw" -> the codecs; nullopt on an unknown name or an empty list
std::optional<std::vector<AudioCodec>> parse_audio_codecs(std::string_view list);

// The codec of f if this client plays it: PCM of 8 or 16 bits, 8-bit
// G.711, 4-bit ADPCM with a consistent block size (MS ADPCM: the standard
// coefficients), AAC-LC / MP3 / Opus at a rate they have. 1 or 2
// channels, 8 to 192 kHz.
std::optional<AudioCodec> audio_codec_of(const AudioFormat& f);

// What f decodes to: f itself for PCM, else 16-bit PCM of its rate and
// channels.
AudioFormat audio_decoded_format(const AudioFormat& f);

// The stateless formats (PCM, G.711, ADPCM): appends the PCM of `in`
// (whole blocks of f; a partial last block is ignored) to out. False if f
// is not one of them.
bool audio_decode(const AudioFormat& f, ByteView in, Bytes* out);

// Any format of audio_codec_of(), packet by packet (AAC, MP3 and Opus
// carry state from one to the next).
class AudioDecoder
{
public:
    explicit AudioDecoder(const AudioFormat& f);
    ~AudioDecoder();
    bool ok() const { return ok_; }
    // appends 16-bit PCM (audio_decoded_format()) to out
    bool decode(ByteView in, Bytes* out);
    // the decoder's own delay in frames (0 but for AAC, MP3): its output
    // for a packet starts this much before the packet's time
    uint32_t delay_frames() const;

private:
    std::unique_ptr<AudioFormat> format_;  // (rdpsnd.h defines it)
    bool ok_ = false;
    std::unique_ptr<ext::Decoder> ext_;
    std::vector<int16_t> pcm_;
};

}  // namespace urdpc
