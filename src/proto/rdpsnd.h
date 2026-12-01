// SPDX-License-Identifier: GPL-3.0-or-later
// Sound output from the server ([MS-RDPEA]), client side, over the static
// virtual channel "rdpsnd". No I/O: messages in, replies and sound out.
//
// The exchange: the server lists its formats and version; the client
// answers with the ones it can play (here: PCM, 8 or 16 bit), its version
// and, from version 6 on, the quality mode; the server may train (answered
// at once); then sound comes as Wave Info + Wave (two messages, the second
// with the first four bytes of the sound in the first) or, from version 8,
// as Wave2 with a timestamp of when it was played on the server. Each block
// is confirmed with the time the client will have played it.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <memory>
#include <vector>

#include "proto/audio_codec.h"
#include "proto/buffer.h"

namespace urdpc {

constexpr const char* kRdpsndChannelName = "rdpsnd";

enum : uint8_t {
    kSndcClose = 0x01,
    kSndcWave = 0x02,
    kSndcSetVolume = 0x03,
    kSndcSetPitch = 0x04,
    kSndcWaveConfirm = 0x05,
    kSndcTraining = 0x06,
    kSndcFormats = 0x07,
    kSndcCryptKey = 0x08,
    kSndcWaveEncrypt = 0x09,
    kSndcUdpWave = 0x0A,
    kSndcUdpWaveLast = 0x0B,
    kSndcQualityMode = 0x0C,
    kSndcWave2 = 0x0D,
};

constexpr uint16_t kWaveFormatPcm = 0x0001;
constexpr uint16_t kRdpsndVersion = 8;  // what this client speaks (Wave2)

// 2.2.2.1.1 AUDIO_FORMAT
struct AudioFormat
{
    uint16_t tag = 0;
    uint16_t channels = 0;
    uint32_t rate = 0;
    uint32_t avg_bytes_per_sec = 0;
    uint16_t block_align = 0;
    uint16_t bits = 0;
    Bytes extra;

    bool operator==(const AudioFormat&) const = default;
};

// 2.2.2.1 Server Audio Formats and Version
struct RdpsndServerFormats
{
    uint32_t flags = 0;
    uint16_t version = 0;
    uint8_t last_block_confirmed = 0;
    std::vector<AudioFormat> formats;
};

std::optional<RdpsndServerFormats> parse_rdpsnd_formats(ByteView body);
// the client's answer (2.2.2.2), whole message with its header
Bytes rdpsnd_client_formats(const std::vector<AudioFormat>& formats, uint16_t version, uint8_t last_block);
Bytes rdpsnd_quality_mode(uint16_t mode);  // 2.2.2.3; 2 = high quality
Bytes rdpsnd_training_confirm(uint16_t timestamp, uint16_t pack_size);  // 2.2.3.2
Bytes rdpsnd_wave_confirm(uint16_t timestamp, uint8_t block);           // 2.2.3.8
// for tests and the fuzz seeds: server messages
Bytes rdpsnd_server_formats(const RdpsndServerFormats& f);
Bytes rdpsnd_wave2(uint16_t timestamp, uint16_t format, uint8_t block, uint32_t audio_timestamp, ByteView data);
// Wave Info + Wave
std::pair<Bytes, Bytes> rdpsnd_wave_info(uint16_t timestamp, uint16_t format, uint8_t block, ByteView data);

// Formats this client plays (proto/audio_codec.h) among `codecs`.
bool rdpsnd_playable(const AudioFormat& f, const std::vector<AudioCodec>& codecs);

struct SoundBlock
{
    // PCM: the client's format, or what it decodes to
    const AudioFormat* format = nullptr;
    const AudioFormat* wire_format = nullptr;  // the client's format as sent
    uint8_t block = 0;
    uint16_t timestamp = 0;
    // Wave2: when the server played it (ms since its local midnight)
    std::optional<uint32_t> audio_timestamp;
    ByteView data;
};

class RdpsndClient
{
public:
    struct Handlers
    {
        // The sound to play. Returns how long until the block has been
        // played, in ms (for the confirmation).
        std::function<uint32_t(const SoundBlock&)> on_sound;
        // The server closed the stream (silence follows).
        std::function<void()> on_close;
        std::function<void(const std::string&)> on_log;
    };

    // codecs: the ones to offer the server (default: all)
    explicit RdpsndClient(Handlers h,
                          std::vector<AudioCodec> codecs = {std::begin(kAllAudioCodecs), std::end(kAllAudioCodecs)})
        : h_(std::move(h)), codecs_(std::move(codecs))
    {
    }

    // One whole channel message. Replies are appended to `out`. False on a
    // protocol error (the channel is then of no further use).
    bool receive(ByteView msg, std::vector<Bytes>* out);

    const std::vector<AudioFormat>& client_formats() const { return formats_; }
    uint16_t server_version() const { return server_version_; }

private:
    bool on_wave(uint16_t ts, uint16_t format, uint8_t block, std::optional<uint32_t> audio_ts, ByteView data,
                 std::vector<Bytes>* out);

    Handlers h_;
    std::vector<AudioCodec> codecs_;
    std::vector<AudioFormat> formats_;
    std::vector<AudioFormat> decoded_formats_;  // per entry of formats_
    Bytes pcm_;
    int last_format_ = -1;  // logged when it changes
    std::unique_ptr<AudioDecoder> decoder_;  // of formats_[decoder_format_]
    int decoder_format_ = -1;
    uint16_t server_version_ = 0;
    uint8_t last_block_ = 0;
    // Wave Info received, its Wave is next
    bool expect_wave_ = false;
    uint16_t info_ts_ = 0;
    uint16_t info_format_ = 0;
    uint8_t info_block_ = 0;
    uint8_t info_head_[4] = {};
    uint32_t info_size_ = 0;
    Bytes wave_;
};

}  // namespace urdpc
