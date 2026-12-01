// SPDX-License-Identifier: GPL-3.0-or-later
// The quality presets of --quality: what this client offers the server. The
// server has no profiles; it serves what a client advertises (the graphics
// pipeline's AVC444, the sound formats it takes) and balances the rest
// (bitrate) itself:
//
//   ultimate  full colour (AVC444, where this client can show it), sound as
//             PCM only
//   high      4:2:0 (AVC420), compressed sound only (no PCM)
//
// --audio-codecs, if given, is the sound formats offered whatever the
// preset.
#pragma once

#include <iterator>
#include <string_view>
#include <vector>

#include "app/options.h"
#include "proto/audio_codec.h"

namespace urdpc {

struct QualityPreset
{
    const char* name;  // --quality
    bool avc444;       // offer AVC444
    bool pcm_audio;    // sound as PCM only; else the compressed formats
};

inline constexpr QualityPreset kQualityPresets[] = {
    {"ultimate", true, true},
    {"high", false, false},
};

// The preset of a name; null for an unknown one.
inline const QualityPreset* quality_preset(std::string_view name)
{
    for (const auto& q : kQualityPresets)
        if (name == q.name)
            return &q;
    return nullptr;
}

struct QualityOffer
{
    bool avc444 = false;
    std::vector<AudioCodec> audio_codecs;
};

// What to offer the server: the preset of o.quality (ultimate if unknown),
// AVC444 only where `avc444_here` (this client can combine and show it),
// o.audio_codecs instead of the preset's if --audio-codecs was given.
inline QualityOffer quality_offer(const Options& o, bool avc444_here)
{
    const QualityPreset* p = quality_preset(o.quality);
    if (!p)
        p = &kQualityPresets[0];
    QualityOffer offer;
    offer.avc444 = p->avc444 && avc444_here;
    if (o.audio_codecs_given) {
        offer.audio_codecs = o.audio_codecs;
    } else if (p->pcm_audio) {
        offer.audio_codecs = {AudioCodec::Pcm};
    } else {
        for (const AudioCodec c : kAllAudioCodecs)
            if (c != AudioCodec::Pcm)
                offer.audio_codecs.push_back(c);
    }
    return offer;
}

}  // namespace urdpc
