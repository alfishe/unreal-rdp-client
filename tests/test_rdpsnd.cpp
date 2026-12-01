// SPDX-License-Identifier: GPL-3.0-or-later
#include <vector>

#include "check.h"
#include "proto/rdpsnd.h"

using namespace urdpc;

namespace {

AudioFormat pcm(uint32_t rate, uint16_t ch = 2, uint16_t bits = 16)
{
    AudioFormat f;
    f.tag = kWaveFormatPcm;
    f.channels = ch;
    f.rate = rate;
    f.bits = bits;
    f.block_align = static_cast<uint16_t>(ch * bits / 8);
    f.avg_bytes_per_sec = rate * f.block_align;
    return f;
}

struct Recorder
{
    std::vector<SoundBlock> blocks;
    std::vector<Bytes> data;
    int closed = 0;
    uint32_t delay = 0;
    RdpsndClient client()
    {
        RdpsndClient::Handlers h;
        h.on_sound = [this](const SoundBlock& b) {
            blocks.push_back(b);
            data.emplace_back(b.data.begin(), b.data.end());
            return delay;
        };
        h.on_close = [this] { closed++; };
        return RdpsndClient(std::move(h));
    }
};

// Server Audio Formats and Version PDU (2.2.2.1), version 5, three formats:
// MS ADPCM with 4 extra bytes, and two PCM
void test_formats_spec_example()
{
    const Bytes m = test::from_hex(
        "07 00 4e 00"            // SNDC_FORMATS, body 78
        "00 00 00 00 00 00 00 00 00 00 00 00 00 00"
        "03 00"                  // 3 formats
        "ff 05 00 00"            // last block 255, version 5, pad
        "02 00 02 00 22 56 00 00 27 57 00 00 00 08 04 00 04 00 20 00 f4 07"  // ADPCM, cbSize 4
        "01 00 02 00 44 ac 00 00 10 b1 02 00 04 00 10 00 00 00"         // PCM 44100 2ch 16
        "01 00 01 00 22 56 00 00 44 ac 00 00 02 00 10 00 00 00");       // PCM 22050 1ch 16
    const auto f = parse_rdpsnd_formats(ByteView(m).subspan(4));
    CHECK(f && f->version == 5 && f->last_block_confirmed == 0xff && f->formats.size() == 3);
    CHECK(f->formats[0].tag == 2 && f->formats[0].extra.size() == 4);
    CHECK(f->formats[1] == pcm(44100));
    CHECK(f->formats[2] == pcm(22050, 1));
    // the ADPCM format has no coefficients: not playable
    const std::vector<AudioCodec> all(std::begin(kAllAudioCodecs), std::end(kAllAudioCodecs));
    CHECK(!rdpsnd_playable(f->formats[0], all) && rdpsnd_playable(f->formats[1], all) &&
          rdpsnd_playable(f->formats[2], all));
    CHECK(!rdpsnd_playable(f->formats[1], {AudioCodec::Alaw}));
}

void test_handshake_and_wave2()
{
    Recorder rec;
    RdpsndClient c = rec.client();
    RdpsndServerFormats sf;
    sf.version = 8;
    AudioFormat wma;
    wma.tag = 0x0161;  // WMA: not played
    wma.channels = 2;
    wma.rate = 48000;
    wma.block_align = 4;
    wma.bits = 16;
    sf.formats = {wma, pcm(48000), pcm(44100), pcm(48000, 2, 24)};
    std::vector<Bytes> out;
    CHECK(c.receive(rdpsnd_server_formats(sf), &out));
    // the playable ones only, in the server's order; then the quality mode
    CHECK(c.client_formats().size() == 2 && c.client_formats()[0] == pcm(48000));
    CHECK(out.size() == 2);
    const auto back = parse_rdpsnd_formats(ByteView(out[0]).subspan(4));
    CHECK(out[0][0] == kSndcFormats && back && back->version == kRdpsndVersion && back->formats.size() == 2);
    CHECK(out[0][2] == out[0].size() - 4);  // BodySize
    CHECK(out[1] == test::from_hex("0c 00 04 00 02 00 00 00"));

    // training: answered at once with the same values
    out.clear();
    CHECK(c.receive(test::from_hex("06 00 04 00 34 12 00 01"), &out));
    CHECK(out.size() == 1 && out[0] == test::from_hex("06 00 04 00 34 12 00 01"));

    // Wave2: sound with the server's time; confirmed with the delay added
    out.clear();
    rec.delay = 70;
    Bytes pcm_data(4 * 480 + 3);  // 480 frames and a stray byte
    for (size_t i = 0; i < pcm_data.size(); i++)
        pcm_data[i] = static_cast<uint8_t>(i);
    CHECK(c.receive(rdpsnd_wave2(0x1000, 0, 7, 49'000'123, pcm_data), &out));
    CHECK(rec.blocks.size() == 1);
    CHECK(rec.blocks[0].format && *rec.blocks[0].format == pcm(48000));
    CHECK(rec.blocks[0].block == 7 && rec.blocks[0].timestamp == 0x1000);
    CHECK(rec.blocks[0].audio_timestamp == 49'000'123u);
    CHECK(rec.data[0].size() == 4 * 480 && rec.data[0][5] == 5);  // whole frames
    CHECK(out.size() == 1 && out[0] == test::from_hex("05 00 04 00 46 10 07 00"));

    // close, volume, pitch
    out.clear();
    CHECK(c.receive(test::from_hex("01 00 00 00"), &out) && rec.closed == 1);
    CHECK(c.receive(test::from_hex("03 00 04 00 ff ff ff ff"), &out));
    CHECK(c.receive(test::from_hex("04 00 04 00 00 00 01 00"), &out));
    CHECK(out.empty());
}

void test_wave_info_and_wave()
{
    Recorder rec;
    RdpsndClient c = rec.client();
    RdpsndServerFormats sf;
    sf.version = 5;  // no quality mode before 6
    sf.formats = {pcm(44100)};
    std::vector<Bytes> out;
    CHECK(c.receive(rdpsnd_server_formats(sf), &out) && out.size() == 1);
    out.clear();
    Bytes d(400);
    for (size_t i = 0; i < d.size(); i++)
        d[i] = static_cast<uint8_t>(i * 3);
    const auto [info, wave] = rdpsnd_wave_info(0xfff0, 0, 255, d);
    CHECK(info.size() == 16 && wave.size() == 400);
    CHECK(c.receive(info, &out) && out.empty() && rec.blocks.empty());
    CHECK(c.receive(wave, &out));
    CHECK(rec.blocks.size() == 1 && !rec.blocks[0].audio_timestamp && rec.data[0] == d);
    CHECK(out.size() == 1 && out[0] == test::from_hex("05 00 04 00 f0 ff ff 00"));
    // a Wave whose size does not match its Wave Info
    CHECK(c.receive(info, &out));
    CHECK(!c.receive(ByteView(wave).first(100), &out));
}

void test_malformed()
{
    Recorder rec;
    RdpsndClient c = rec.client();
    std::vector<Bytes> out;
    // sound before any format, unknown format number, short headers
    CHECK(!c.receive(rdpsnd_wave2(1, 0, 0, 0, Bytes(8)), &out));
    RdpsndServerFormats sf;
    sf.version = 8;
    sf.formats = {pcm(48000)};
    CHECK(c.receive(rdpsnd_server_formats(sf), &out));
    CHECK(!c.receive(rdpsnd_wave2(1, 1, 0, 0, Bytes(8)), &out));
    CHECK(!c.receive(test::from_hex("0d 00"), &out));
    CHECK(!c.receive(test::from_hex("0d 00 08 00 00 00 00 00 00 00 00 00"), &out));  // body shorter than 12
    CHECK(!c.receive(test::from_hex("07 00 40 00 00"), &out));                          // BodySize beyond the data
    CHECK(!c.receive(test::from_hex("06 00 02 00 00 00"), &out));                       // short training
    CHECK(!c.receive(test::from_hex("02 00 04 00 00 00 00 00"), &out));                 // short Wave Info
    CHECK(!c.receive(test::from_hex("02 00 02 00 00 00 00 00 00 00 00 00 00 00 00 00"), &out));  // size < 8
    CHECK(!c.receive(test::from_hex("08 00 00 00"), &out));  // crypt key: never asked for
    CHECK(!c.receive({}, &out));
    // formats: count larger than what follows
    CHECK(!parse_rdpsnd_formats(test::from_hex("00000000 00000000 00000000 0000 0200 00 0800 00 "
                                                "0100 0200 80bb0000 00ee0200 0400 1000 0000")));
    CHECK(rec.blocks.empty());
}

}  // namespace

int main()
{
    test_formats_spec_example();
    test_handshake_and_wave2();
    test_wave_info_and_wave();
    test_malformed();
    return test::result();
}
