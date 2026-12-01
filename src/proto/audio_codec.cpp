// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/audio_codec.h"

#include <algorithm>

#include "proto/audio_codec_ext.h"
#include "proto/rdpsnd.h"

namespace urdpc {

namespace {

constexpr int kImaSteps[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr int kImaIndex[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

constexpr int kMsCoef1[7] = {256, 512, 0, 192, 240, 460, 392};
constexpr int kMsCoef2[7] = {0, -256, 0, 64, 0, -208, -232};
constexpr int kMsAdapt[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};

int get16(const uint8_t* p)
{
    return static_cast<int16_t>(static_cast<uint16_t>(p[0] | (p[1] << 8)));
}

void put16(Bytes* out, int v)
{
    out->push_back(static_cast<uint8_t>(v & 0xFF));
    out->push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

uint32_t samples_per_block(const AudioFormat& f)
{
    return f.extra.size() >= 2 ? static_cast<uint32_t>(f.extra[0] | (f.extra[1] << 8)) : 0;
}

int16_t alaw_to_pcm(uint8_t a)
{
    a ^= 0x55;
    int t = (a & 0x0F) << 4;
    const int seg = (a & 0x70) >> 4;
    switch (seg) {
    case 0: t += 8; break;
    case 1: t += 0x108; break;
    default: t = (t + 0x108) << (seg - 1); break;
    }
    return static_cast<int16_t>(a & 0x80 ? t : -t);
}

int16_t mulaw_to_pcm(uint8_t u)
{
    u = static_cast<uint8_t>(~u);
    int t = ((u & 0x0F) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return static_cast<int16_t>(u & 0x80 ? 0x84 - t : t - 0x84);
}

struct Ima
{
    int pred;
    int index;
    int expand(int n)
    {
        const int step = kImaSteps[index];
        int diff = step >> 3;
        if (n & 4)
            diff += step;
        if (n & 2)
            diff += step >> 1;
        if (n & 1)
            diff += step >> 2;
        pred = std::clamp(n & 8 ? pred - diff : pred + diff, -32768, 32767);
        index = std::clamp(index + kImaIndex[n & 7], 0, 88);
        return pred;
    }
};

struct Ms
{
    int pred = 0, delta = 16, s1 = 0, s2 = 0;
    int expand(int n)
    {
        const int sn = n >= 8 ? n - 16 : n;
        const int predict = (s1 * kMsCoef1[pred] + s2 * kMsCoef2[pred]) / 256;
        const int s = std::clamp(predict + sn * delta, -32768, 32767);
        s2 = s1;
        s1 = s;
        delta = std::max(16, (kMsAdapt[n] * delta) / 256);
        return s;
    }
};

}  // namespace

std::optional<AudioCodec> audio_codec_by_name(std::string_view name)
{
    for (AudioCodec c : kAllAudioCodecs)
        if (name == audio_codec_name(c))
            return c;
    return std::nullopt;
}

const char* audio_codec_name(AudioCodec c)
{
    switch (c) {
    case AudioCodec::Pcm: return "pcm";
    case AudioCodec::Alaw: return "alaw";
    case AudioCodec::Mulaw: return "mulaw";
    case AudioCodec::ImaAdpcm: return "ima-adpcm";
    case AudioCodec::MsAdpcm: return "ms-adpcm";
    case AudioCodec::Aac: return "aac";
    case AudioCodec::Mp3: return "mp3";
    case AudioCodec::Opus: return "opus";
    }
    return "?";
}

std::optional<std::vector<AudioCodec>> parse_audio_codecs(std::string_view list)
{
    std::vector<AudioCodec> out;
    for (;;) {
        const size_t comma = list.find(',');
        const auto c = audio_codec_by_name(list.substr(0, comma));
        if (!c)
            return std::nullopt;
        if (std::find(out.begin(), out.end(), *c) == out.end())
            out.push_back(*c);
        if (comma == std::string_view::npos)
            break;
        list.remove_prefix(comma + 1);
    }
    return out;
}

std::optional<AudioCodec> audio_codec_of(const AudioFormat& f)
{
    if (f.channels < 1 || f.channels > 2 || f.rate < 8000 || f.rate > 192000)
        return std::nullopt;
    const uint32_t ch = f.channels;
    switch (f.tag) {
    case kWaveFormatPcm:
        if ((f.bits == 8 || f.bits == 16) && f.block_align == ch * f.bits / 8)
            return AudioCodec::Pcm;
        return std::nullopt;
    case kWaveFormatAlaw:
    case kWaveFormatMulaw:
        if (f.bits == 8 && f.block_align == ch)
            return f.tag == kWaveFormatAlaw ? AudioCodec::Alaw : AudioCodec::Mulaw;
        return std::nullopt;
    case kWaveFormatImaAdpcm: {
        const uint32_t spb = samples_per_block(f);
        if (f.bits == 4 && spb >= 9 && (spb - 1) % 8 == 0 && f.block_align == 4 * ch + (spb - 1) / 8 * 4 * ch)
            return AudioCodec::ImaAdpcm;
        return std::nullopt;
    }
    case kWaveFormatMsAdpcm: {
        const uint32_t spb = samples_per_block(f);
        if (f.bits != 4 || spb < 2 || f.extra.size() < 4 + 28 || f.block_align != 7 * ch + ((spb - 2) * ch + 1) / 2)
            return std::nullopt;
        if ((f.extra[2] | (f.extra[3] << 8)) != 7)
            return std::nullopt;
        for (int i = 0; i < 7; i++)
            if (get16(&f.extra[4 + 4 * i]) != kMsCoef1[i] || get16(&f.extra[6 + 4 * i]) != kMsCoef2[i])
                return std::nullopt;
        return AudioCodec::MsAdpcm;
    }
    case kWaveFormatAac:
        return ext::rate_ok(ext::Codec::Aac, f.rate) ? std::optional(AudioCodec::Aac) : std::nullopt;
    case kWaveFormatMp3:
        return ext::rate_ok(ext::Codec::Mp3, f.rate) ? std::optional(AudioCodec::Mp3) : std::nullopt;
    case kWaveFormatOpus:
        return ext::rate_ok(ext::Codec::Opus, f.rate) ? std::optional(AudioCodec::Opus) : std::nullopt;
    default: return std::nullopt;
    }
}

AudioFormat audio_decoded_format(const AudioFormat& f)
{
    if (f.tag == kWaveFormatPcm)
        return f;
    AudioFormat p;
    p.tag = kWaveFormatPcm;
    p.channels = f.channels;
    p.rate = f.rate;
    p.bits = 16;
    p.block_align = static_cast<uint16_t>(2 * f.channels);
    p.avg_bytes_per_sec = f.rate * p.block_align;
    return p;
}

bool audio_decode(const AudioFormat& f, ByteView in, Bytes* out)
{
    const auto codec = audio_codec_of(f);
    if (!codec)
        return false;
    const int ch = f.channels;
    switch (*codec) {
    case AudioCodec::Pcm:
        out->insert(out->end(), in.begin(), in.end());
        return true;
    case AudioCodec::Alaw:
    case AudioCodec::Mulaw:
        out->reserve(out->size() + in.size() * 2);
        for (const uint8_t b : in)
            put16(out, *codec == AudioCodec::Alaw ? alaw_to_pcm(b) : mulaw_to_pcm(b));
        return true;
    case AudioCodec::ImaAdpcm: {
        const uint32_t spb = samples_per_block(f);
        std::vector<int16_t> pcm(static_cast<size_t>(spb) * ch);
        for (size_t b = 0; b + f.block_align <= in.size(); b += f.block_align) {
            const uint8_t* p = in.data() + b;
            Ima st[2];
            for (int c = 0; c < ch; c++) {
                st[c] = {get16(p + 4 * c), std::min<int>(p[4 * c + 2], 88)};
                pcm[c] = static_cast<int16_t>(st[c].pred);
            }
            p += 4 * ch;
            // per channel 4 bytes (8 samples, low nibble first), in turn
            for (uint32_t fr = 1; fr < spb; fr += 8)
                for (int c = 0; c < ch; c++)
                    for (uint32_t k = 0; k < 8; k += 2, p++) {
                        pcm[(fr + k) * ch + c] = static_cast<int16_t>(st[c].expand(*p & 0x0F));
                        pcm[(fr + k + 1) * ch + c] = static_cast<int16_t>(st[c].expand(*p >> 4));
                    }
            for (const int16_t s : pcm)
                put16(out, s);
        }
        return true;
    }
    case AudioCodec::MsAdpcm: {
        const uint32_t spb = samples_per_block(f);
        for (size_t b = 0; b + f.block_align <= in.size(); b += f.block_align) {
            const uint8_t* p = in.data() + b;
            Ms st[2];
            for (int c = 0; c < ch; c++)
                st[c].pred = std::min<int>(p[c], 6);
            p += ch;
            for (int c = 0; c < ch; c++, p += 2)
                st[c].delta = get16(p);
            for (int c = 0; c < ch; c++, p += 2)
                st[c].s1 = get16(p);
            for (int c = 0; c < ch; c++, p += 2)
                st[c].s2 = get16(p);
            // the header holds the first two samples, the older one last
            for (int c = 0; c < ch; c++)
                put16(out, st[c].s2);
            for (int c = 0; c < ch; c++)
                put16(out, st[c].s1);
            bool high = true;
            for (uint32_t fr = 2; fr < spb; fr++)
                for (int c = 0; c < ch; c++) {
                    const int n = high ? *p >> 4 : *p++ & 0x0F;
                    high = !high;
                    put16(out, st[c].expand(n));
                }
        }
        return true;
    }
    case AudioCodec::Aac:
    case AudioCodec::Mp3:
    case AudioCodec::Opus: return false;  // AudioDecoder
    }
    return false;
}

namespace {

std::optional<ext::Codec> ext_codec(AudioCodec c)
{
    switch (c) {
    case AudioCodec::Aac: return ext::Codec::Aac;
    case AudioCodec::Mp3: return ext::Codec::Mp3;
    case AudioCodec::Opus: return ext::Codec::Opus;
    default: return std::nullopt;
    }
}

}  // namespace

AudioDecoder::AudioDecoder(const AudioFormat& f) : format_(std::make_unique<AudioFormat>(f))
{
    const auto c = audio_codec_of(f);
    if (!c)
        return;
    if (const auto e = ext_codec(*c)) {
        ext_ = ext::make_decoder(*e, f.rate, f.channels);
        ok_ = ext_ != nullptr;
    } else {
        ok_ = true;
    }
}

AudioDecoder::~AudioDecoder() = default;

uint32_t AudioDecoder::delay_frames() const
{
    return ext_ ? ext_->delay() : 0;
}

bool AudioDecoder::decode(ByteView in, Bytes* out)
{
    if (!ok_)
        return false;
    if (!ext_)
        return audio_decode(*format_, in, out);
    pcm_.clear();
    if (!ext_->decode(in.data(), in.size(), &pcm_))
        return false;
    out->reserve(out->size() + pcm_.size() * 2);
    for (const int16_t s : pcm_)
        put16(out, s);
    return true;
}

}  // namespace urdpc
