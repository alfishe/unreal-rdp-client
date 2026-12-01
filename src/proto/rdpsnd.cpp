// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/rdpsnd.h"

#include <algorithm>
#include <string>

namespace urdpc {

namespace {

void header(Writer& w, uint8_t type)
{
    w.u8(type);
    w.u8(0);
    w.u16le(0);  // BodySize, set by finish()
}

Bytes finish(Writer& w)
{
    Bytes b = w.take();
    const auto body = static_cast<uint16_t>(b.size() - 4);
    b[2] = static_cast<uint8_t>(body);
    b[3] = static_cast<uint8_t>(body >> 8);
    return b;
}

void write_format(Writer& w, const AudioFormat& f)
{
    w.u16le(f.tag);
    w.u16le(f.channels);
    w.u32le(f.rate);
    w.u32le(f.avg_bytes_per_sec);
    w.u16le(f.block_align);
    w.u16le(f.bits);
    w.u16le(static_cast<uint16_t>(f.extra.size()));
    w.bytes(f.extra);
}

}  // namespace

std::optional<RdpsndServerFormats> parse_rdpsnd_formats(ByteView body)
{
    Reader r(body);
    RdpsndServerFormats f;
    f.flags = r.u32le();
    r.u32le();  // dwVolume
    r.u32le();  // dwPitch
    r.u16le();  // wDGramPort
    const uint16_t n = r.u16le();
    f.last_block_confirmed = r.u8();
    f.version = r.u16le();
    r.u8();  // bPad
    for (uint16_t i = 0; i < n && r.ok(); i++) {
        AudioFormat a;
        a.tag = r.u16le();
        a.channels = r.u16le();
        a.rate = r.u32le();
        a.avg_bytes_per_sec = r.u32le();
        a.block_align = r.u16le();
        a.bits = r.u16le();
        const uint16_t extra = r.u16le();
        const ByteView x = r.bytes(extra);
        a.extra.assign(x.begin(), x.end());
        f.formats.push_back(std::move(a));
    }
    if (!r.ok())
        return std::nullopt;
    return f;
}

Bytes rdpsnd_server_formats(const RdpsndServerFormats& f)
{
    Writer w;
    header(w, kSndcFormats);
    w.u32le(f.flags);
    w.u32le(0);
    w.u32le(0);
    w.u16le(0);
    w.u16le(static_cast<uint16_t>(f.formats.size()));
    w.u8(f.last_block_confirmed);
    w.u16le(f.version);
    w.u8(0);
    for (const auto& a : f.formats)
        write_format(w, a);
    return finish(w);
}

Bytes rdpsnd_client_formats(const std::vector<AudioFormat>& formats, uint16_t version, uint8_t last_block)
{
    Writer w;
    header(w, kSndcFormats);
    w.u32le(0x00000001);  // TSSNDCAPS_ALIVE
    w.u32le(0xFFFFFFFF);  // dwVolume: full, both channels
    w.u32le(0x00010000);  // dwPitch: normal
    w.u16le(0);           // wDGramPort: no UDP
    w.u16le(static_cast<uint16_t>(formats.size()));
    w.u8(last_block);
    w.u16le(version);
    w.u8(0);
    for (const auto& a : formats)
        write_format(w, a);
    return finish(w);
}

Bytes rdpsnd_quality_mode(uint16_t mode)
{
    Writer w;
    header(w, kSndcQualityMode);
    w.u16le(mode);
    w.u16le(0);
    return finish(w);
}

Bytes rdpsnd_training_confirm(uint16_t timestamp, uint16_t pack_size)
{
    Writer w;
    header(w, kSndcTraining);
    w.u16le(timestamp);
    w.u16le(pack_size);
    return finish(w);
}

Bytes rdpsnd_wave_confirm(uint16_t timestamp, uint8_t block)
{
    Writer w;
    header(w, kSndcWaveConfirm);
    w.u16le(timestamp);
    w.u8(block);
    w.u8(0);
    return finish(w);
}

Bytes rdpsnd_wave2(uint16_t timestamp, uint16_t format, uint8_t block, uint32_t audio_timestamp, ByteView data)
{
    Writer w;
    header(w, kSndcWave2);
    w.u16le(timestamp);
    w.u16le(format);
    w.u8(block);
    w.zeros(3);
    w.u32le(audio_timestamp);
    w.bytes(data);
    return finish(w);
}

std::pair<Bytes, Bytes> rdpsnd_wave_info(uint16_t timestamp, uint16_t format, uint8_t block, ByteView data)
{
    Writer w;
    header(w, kSndcWave);
    w.u16le(timestamp);
    w.u16le(format);
    w.u8(block);
    w.zeros(3);
    uint8_t head[4] = {};
    std::copy_n(data.begin(), std::min<size_t>(4, data.size()), head);
    w.bytes(head, 4);
    Bytes info = w.take();
    const auto body = static_cast<uint16_t>(data.size() + 8);
    info[2] = static_cast<uint8_t>(body);
    info[3] = static_cast<uint8_t>(body >> 8);
    Bytes wave(4, 0);  // bPad, stands for the first four bytes
    if (data.size() > 4)
        wave.insert(wave.end(), data.begin() + 4, data.end());
    return {std::move(info), std::move(wave)};
}

bool rdpsnd_playable(const AudioFormat& f, const std::vector<AudioCodec>& codecs)
{
    const auto c = audio_codec_of(f);
    return c && std::find(codecs.begin(), codecs.end(), *c) != codecs.end();
}

bool RdpsndClient::receive(ByteView msg, std::vector<Bytes>* out)
{
    if (expect_wave_) {
        // the Wave PDU: no header of its own, the first four bytes are the
        // ones the Wave Info carried
        expect_wave_ = false;
        if (msg.size() < 4 || msg.size() != info_size_)
            return false;
        wave_.assign(msg.begin(), msg.end());
        std::copy_n(info_head_, 4, wave_.begin());
        return on_wave(info_ts_, info_format_, info_block_, std::nullopt, wave_, out);
    }
    Reader r(msg);
    const uint8_t type = r.u8();
    r.u8();
    const uint16_t size = r.u16le();
    if (!r.ok())
        return false;
    // BodySize of a Wave Info counts the Wave that follows
    ByteView body = r.rest();
    if (type != kSndcWave) {
        if (size > body.size())
            return false;
        body = body.first(size);
    }
    Reader b(body);
    switch (type) {
    case kSndcFormats: {
        const auto f = parse_rdpsnd_formats(body);
        if (!f)
            return false;
        server_version_ = f->version;
        last_block_ = f->last_block_confirmed;
        formats_.clear();
        decoded_formats_.clear();
        last_format_ = -1;
        decoder_.reset();
        decoder_format_ = -1;
        for (const auto& a : f->formats)
            if (rdpsnd_playable(a, codecs_)) {
                formats_.push_back(a);
                decoded_formats_.push_back(audio_decoded_format(a));
            }
        if (h_.on_log)
            h_.on_log("sound: server version " + std::to_string(f->version) + ", " +
                      std::to_string(f->formats.size()) + " formats, " + std::to_string(formats_.size()) +
                      " playable");
        out->push_back(rdpsnd_client_formats(formats_, kRdpsndVersion, last_block_));
        if (f->version >= 6)
            out->push_back(rdpsnd_quality_mode(2));
        return true;
    }
    case kSndcTraining: {
        const uint16_t ts = b.u16le();
        const uint16_t pack = b.u16le();
        if (!b.ok())
            return false;
        out->push_back(rdpsnd_training_confirm(ts, pack));
        return true;
    }
    case kSndcWave: {
        info_ts_ = b.u16le();
        info_format_ = b.u16le();
        info_block_ = b.u8();
        b.skip(3);
        const ByteView head = b.bytes(4);
        if (!b.ok() || size < 8)
            return false;
        std::copy(head.begin(), head.end(), info_head_);
        info_size_ = static_cast<uint32_t>(size) - 8;
        expect_wave_ = true;
        return true;
    }
    case kSndcWave2: {
        const uint16_t ts = b.u16le();
        const uint16_t format = b.u16le();
        const uint8_t block = b.u8();
        b.skip(3);
        const uint32_t audio_ts = b.u32le();
        const ByteView data = b.rest();
        if (!b.ok())
            return false;
        return on_wave(ts, format, block, audio_ts, data, out);
    }
    case kSndcClose:
        if (h_.on_close)
            h_.on_close();
        return true;
    case kSndcSetVolume:
    case kSndcSetPitch:
        return true;  // the local volume is the user's
    default:
        // encryption and UDP are never asked for (no UDP port, no crypt)
        return false;
    }
}

bool RdpsndClient::on_wave(uint16_t ts, uint16_t format, uint8_t block, std::optional<uint32_t> audio_ts,
                           ByteView data, std::vector<Bytes>* out)
{
    if (format >= formats_.size())
        return false;
    const AudioFormat& f = formats_[format];
    if (last_format_ != format) {
        last_format_ = format;
        if (h_.on_log)
            h_.on_log("sound: " + std::string(audio_codec_name(audio_codec_of(f).value_or(AudioCodec::Pcm))) + " " +
                      std::to_string(f.rate) + " Hz, " + std::to_string(f.channels) + " channel(s), " +
                      std::to_string(f.avg_bytes_per_sec * 8 / 1000) + " kbit/s");
    }
    SoundBlock s;
    s.format = &decoded_formats_[format];
    s.wire_format = &f;
    s.block = block;
    s.timestamp = ts;
    s.audio_timestamp = audio_ts;
    if (f.tag == kWaveFormatPcm) {
        s.data = data.first(data.size() - data.size() % f.block_align);  // whole frames
    } else {
        if (decoder_format_ != format) {
            decoder_ = std::make_unique<AudioDecoder>(f);
            decoder_format_ = format;
            if (!decoder_->ok())
                return false;
        }
        pcm_.clear();
        const bool blocks = audio_codec_of(f) <= AudioCodec::MsAdpcm;  // whole blocks only
        if (!decoder_->decode(blocks ? data.first(data.size() - data.size() % f.block_align) : data, &pcm_))
            return false;
        s.data = pcm_;
        // the decoder's output starts this much before the packet's sound:
        // the time of what is played is earlier by that
        // (ms of the day: across midnight too)
        if (s.audio_timestamp && decoder_->delay_frames()) {
            constexpr uint32_t kDay = 86'400'000;
            const auto ms = static_cast<uint32_t>((uint64_t{decoder_->delay_frames()} * 1000 + f.rate / 2) / f.rate);
            *s.audio_timestamp = (*s.audio_timestamp % kDay + kDay - ms % kDay) % kDay;
        }
    }
    const uint32_t delay = h_.on_sound ? h_.on_sound(s) : 0;
    last_block_ = block;
    out->push_back(rdpsnd_wave_confirm(static_cast<uint16_t>(ts + delay), block));
    return true;
}

}  // namespace urdpc
