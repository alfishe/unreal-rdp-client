// SPDX-License-Identifier: GPL-3.0-or-later
// Decoders of the sound formats that come from codec libraries (3rdparty/):
// AAC-LC (FDK AAC), MP3 (minimp3), Opus (libopus). Internal to
// audio_codec.cpp: use AudioDecoder.
//
// Packets as FreeRDP and unreal-rdp send them: raw AAC access units (the
// decoder configured from the format: AAC-LC, its rate and channels), MP3
// frames with their headers, Opus packets.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace urdpc::ext {

enum class Codec { Aac, Mp3, Opus };

class Decoder
{
public:
    virtual ~Decoder() = default;
    // one packet (MP3: one or more frames) -> interleaved 16-bit PCM
    // appended to out
    virtual bool decode(const uint8_t* data, size_t size, std::vector<int16_t>* out) = 0;
    // the decoder's own delay in frames, as the library reports it: what
    // comes out of a packet starts this much before the packet's sound
    // (AAC: known after the first packet)
    uint32_t delay() const { return delay_; }

protected:
    uint32_t delay_ = 0;
};

// nullptr if the library refuses the parameters
std::unique_ptr<Decoder> make_decoder(Codec c, uint32_t rate, uint16_t channels);

bool rate_ok(Codec c, uint32_t rate);

}  // namespace urdpc::ext
