// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/audio_codec.h"

#include <cmath>
#include <numbers>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "check.h"
#include "proto/rdpsnd.h"

using namespace urdpc;

namespace {

Bytes read_file(const std::string& name)
{
    std::ifstream in(std::string(URDPC_TEST_DATA_DIR) + "/audio/" + name, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

uint32_t le(const Bytes& b, size_t at, int n)
{
    uint32_t v = 0;
    for (int i = n - 1; i >= 0; i--)
        v = v << 8 | b[at + i];
    return v;
}

// a WAV file's format and data
struct Wav
{
    AudioFormat format;
    Bytes data;
};

Wav read_wav(const std::string& name)
{
    const Bytes b = read_file(name);
    Wav w;
    CHECK(b.size() > 12 && std::string(b.begin(), b.begin() + 4) == "RIFF");
    for (size_t at = 12; at + 8 <= b.size();) {
        const std::string id(b.begin() + at, b.begin() + at + 4);
        const uint32_t size = le(b, at + 4, 4);
        const size_t body = at + 8;
        if (id == "fmt ") {
            w.format.tag = static_cast<uint16_t>(le(b, body, 2));
            w.format.channels = static_cast<uint16_t>(le(b, body + 2, 2));
            w.format.rate = le(b, body + 4, 4);
            w.format.avg_bytes_per_sec = le(b, body + 8, 4);
            w.format.block_align = static_cast<uint16_t>(le(b, body + 12, 2));
            w.format.bits = static_cast<uint16_t>(le(b, body + 14, 2));
            if (size >= 18) {
                const uint32_t extra = le(b, body + 16, 2);
                w.format.extra.assign(b.begin() + body + 18, b.begin() + body + 18 + extra);
            }
        } else if (id == "data") {
            w.data.assign(b.begin() + body, b.begin() + body + std::min<size_t>(size, b.size() - body));
        }
        at = body + size + (size & 1);
    }
    return w;
}

uint64_t fnv(const Bytes& b)
{
    uint64_t h = 1469598103934665603ULL;
    for (const uint8_t c : b) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

int16_t sample(const Bytes& b, size_t i)
{
    return static_cast<int16_t>(static_cast<uint16_t>(b[2 * i] | (b[2 * i + 1] << 8)));
}

double snr(const Bytes& a, const Bytes& ref)
{
    double s = 0, n = 0;
    for (size_t i = 0; i < ref.size() / 2; i++) {
        const double r = sample(ref, i), d = sample(a, i) - r;
        s += r * r;
        n += d * d;
    }
    return n == 0 ? 200 : 10 * std::log10(s / n);
}

// ffmpeg's encoders, decoded by us and by ffmpeg
void test_ffmpeg_vectors()
{
    const struct
    {
        const char* name;
        AudioCodec codec;
        bool exact;
    } cases[] = {
        {"pcm_alaw", AudioCodec::Alaw, true},
        {"pcm_mulaw", AudioCodec::Mulaw, true},
        {"adpcm_ms", AudioCodec::MsAdpcm, true},
        // ffmpeg multiplies the IMA step out (see the README)
        {"adpcm_ima_wav", AudioCodec::ImaAdpcm, false},
    };
    for (const auto& c : cases) {
        const Wav w = read_wav(std::string(c.name) + ".wav");
        const Bytes ref = read_file(std::string(c.name) + ".dec");
        CHECK(!ref.empty() && audio_codec_of(w.format) == c.codec);
        const AudioFormat out_format = audio_decoded_format(w.format);
        CHECK(out_format.tag == kWaveFormatPcm && out_format.bits == 16 && out_format.channels == w.format.channels &&
              out_format.rate == w.format.rate && out_format.block_align == 2 * w.format.channels);
        Bytes pcm;
        CHECK(audio_decode(w.format, w.data, &pcm));
        CHECK_EQ(pcm.size(), ref.size());
        const double q = snr(pcm, ref);
        std::printf("%-14s %5zu bytes -> %5zu, %.1f dB from ffmpeg's\n", c.name, w.data.size(), pcm.size(), q);
        if (c.exact)
            CHECK(pcm == ref);
        else
            CHECK(q > 40);
    }
}

// the server's encoder: decoded as the server's own (reference) decoder does
void test_server_vectors()
{
    const struct
    {
        const char* name;
        uint64_t hash;  // of the server's test_audio_codec decoding
    } cases[] = {
        {"urdp_ima_adpcm.wav", 0xe12f08cea669cddbULL},
        {"urdp_ms_adpcm.wav", 0x66ba56ac5c010773ULL},
    };
    for (const auto& c : cases) {
        const Wav w = read_wav(c.name);
        CHECK(audio_codec_of(w.format).has_value());
        Bytes pcm;
        CHECK(audio_decode(w.format, w.data, &pcm));
        CHECK_EQ(fnv(pcm), c.hash);
    }
}

// a partial block at the end is left out, a lone byte too
void test_partial_blocks()
{
    const Wav w = read_wav("adpcm_ms.wav");
    Bytes one, cut;
    CHECK(audio_decode(w.format, ByteView(w.data).first(w.format.block_align), &one));
    CHECK(audio_decode(w.format, ByteView(w.data).first(2 * w.format.block_align - 1), &cut));
    CHECK(one == cut && one.size() == 4 * (w.format.extra[0] | (w.format.extra[1] << 8)));
    Bytes none;
    CHECK(audio_decode(w.format, ByteView(w.data).first(3), &none) && none.empty());
}

void test_formats_refused()
{
    const AudioFormat ms = read_wav("adpcm_ms.wav").format;
    const AudioFormat ima = read_wav("adpcm_ima_wav.wav").format;
    auto refused = [](AudioFormat f, auto change) {
        change(f);
        Bytes out;
        return !audio_codec_of(f) && !audio_decode(f, Bytes(4096), &out);
    };
    CHECK(refused(ms, [](AudioFormat& f) { f.extra[4] = 1; }));      // coefficients not the standard ones
    CHECK(refused(ms, [](AudioFormat& f) { f.extra.resize(4); }));   // none
    CHECK(refused(ms, [](AudioFormat& f) { f.block_align++; }));     // block size and spb disagree
    CHECK(refused(ima, [](AudioFormat& f) { f.extra[0]++; }));       // spb not 8n+1
    CHECK(refused(ima, [](AudioFormat& f) { f.bits = 3; }));         // 3-bit IMA
    CHECK(refused(ima, [](AudioFormat& f) { f.channels = 3; }));
    CHECK(refused(ima, [](AudioFormat& f) { f.extra.clear(); }));
    AudioFormat a;
    a.tag = kWaveFormatAlaw;
    a.channels = 2;
    a.rate = 8000;
    a.bits = 8;
    a.block_align = 2;
    CHECK(audio_codec_of(a) == AudioCodec::Alaw);
    CHECK(refused(a, [](AudioFormat& f) { f.bits = 16; }));
    CHECK(refused(a, [](AudioFormat& f) { f.rate = 4000; }));
    CHECK(refused(a, [](AudioFormat& f) { f.tag = 0x0161; }));  // WMA
}

void test_codec_names()
{
    for (AudioCodec c : kAllAudioCodecs)
        CHECK(audio_codec_by_name(audio_codec_name(c)) == c);
    CHECK(!audio_codec_by_name("wma"));
    const auto l = parse_audio_codecs("ms-adpcm,pcm,ms-adpcm");
    CHECK(l && l->size() == 2 && (*l)[0] == AudioCodec::MsAdpcm && (*l)[1] == AudioCodec::Pcm);
    CHECK(!parse_audio_codecs(""));
    CHECK(!parse_audio_codecs("pcm,"));
    CHECK(!parse_audio_codecs("pcm,wma"));
}

// the sound channel offers only the codecs asked for, and hands on PCM
void test_rdpsnd_decodes()
{
    const Wav ms = read_wav("urdp_ms_adpcm.wav");
    AudioFormat pcm48 = audio_decoded_format(ms.format);
    for (const bool with_ms : {true, false}) {
        std::vector<SoundBlock> blocks;
        Bytes got;
        RdpsndClient::Handlers h;
        h.on_sound = [&](const SoundBlock& b) {
            blocks.push_back(b);
            got.insert(got.end(), b.data.begin(), b.data.end());
            return 0u;
        };
        std::vector<AudioCodec> codecs{AudioCodec::Pcm};
        if (with_ms)
            codecs.push_back(AudioCodec::MsAdpcm);
        RdpsndClient c(std::move(h), codecs);
        RdpsndServerFormats sf;
        sf.version = 8;
        sf.formats = {ms.format, pcm48};
        std::vector<Bytes> out;
        CHECK(c.receive(rdpsnd_server_formats(sf), &out));
        CHECK_EQ(c.client_formats().size(), with_ms ? 2u : 1u);
        if (!with_ms) {
            CHECK(c.client_formats()[0] == pcm48);
            continue;
        }
        CHECK(c.client_formats()[0] == ms.format);
        // two blocks in one Wave2, then a block in a Wave Info + Wave
        const ByteView two = ByteView(ms.data).first(2 * ms.format.block_align);
        out.clear();
        CHECK(c.receive(rdpsnd_wave2(1, 0, 1, 100, two), &out));
        Bytes want;
        CHECK(audio_decode(ms.format, two, &want));
        CHECK(blocks.size() == 1 && blocks[0].format && *blocks[0].format == pcm48);
        CHECK(blocks[0].wire_format && *blocks[0].wire_format == ms.format);
        CHECK(got == want);
        // PCM as it comes
        got.clear();
        const Bytes raw(4 * 10, 7);
        CHECK(c.receive(rdpsnd_wave2(2, 1, 2, 200, raw), &out));
        CHECK(blocks.size() == 2 && *blocks[1].format == pcm48 && *blocks[1].wire_format == pcm48 && got == raw);
    }
}

AudioFormat lib_format(uint16_t tag)
{
    AudioFormat f;
    f.tag = tag;
    f.channels = 2;
    f.rate = 48000;
    f.bits = 16;
    f.block_align = 4;
    f.avg_bytes_per_sec = 16000;
    return f;
}

// unreal-rdp's test_audio_codec signal: a 1 s sweep (200 Hz to 4 kHz),
// then 440 Hz left, 1000 Hz right, at half scale
std::vector<int16_t> server_signal(uint32_t frames)
{
    std::vector<int16_t> s(static_cast<size_t>(frames) * 2);
    double ph = 0;
    for (uint32_t i = 0; i < frames; i++) {
        const double t = i / 48000.0;
        double l, r;
        if (i < 48000) {
            ph += 2 * std::numbers::pi * (200 + 3800 * t);
            l = r = 0.5 * std::sin(ph / 48000.0);
        } else {
            l = 0.5 * std::sin(2 * std::numbers::pi * 440 * t);
            r = 0.5 * std::sin(2 * std::numbers::pi * 1000 * t);
        }
        s[2 * i] = static_cast<int16_t>(l * 32767);
        s[2 * i + 1] = static_cast<int16_t>(r * 32767);
    }
    return s;
}

// unreal-rdp's encoder, packet by packet ("u32le length, bytes"). Each
// packet's sound placed as the client plays it: at the block's time less
// the encoder's delay (the server's stamp) less the decoder's (ours). The
// sound must land where it was (the delays are real) and sound as on the
// server. (Not compared bit for bit: float and SIMD paths differ by CPU.)
void test_server_packets()
{
    const struct
    {
        const char* name;
        uint16_t tag;
        uint32_t spb, enc_delay, dec_delay;
        double min_snr;  // as unreal-rdp's test
    } cases[] = {
#if URDPC_AAC
        {"urdp_aac.pkts", kWaveFormatAac, 1024, 2048, 1024, 50},
#endif
        {"urdp_mp3.pkts", kWaveFormatMp3, 1152, 528, 529, 60},
        {"urdp_opus.pkts", kWaveFormatOpus, 480, 120, 0, 35},
    };
    constexpr uint32_t kFrames = 48000 * 3;
    const auto src = server_signal(kFrames);
    for (const auto& c : cases) {
        const Bytes b = read_file(c.name);
        AudioDecoder d(lib_format(c.tag));
        CHECK(!b.empty() && d.ok());
        std::vector<int16_t> heard(src.size(), 0);
        size_t packets = 0;
        for (size_t at = 0, k = 0; at + 4 <= b.size(); k++) {
            const uint32_t n = le(b, at, 4);
            CHECK(at + 4 + n <= b.size());
            if (at + 4 + n > b.size())
                break;
            Bytes pcm;
            CHECK(d.decode(ByteView(b).subspan(at + 4, n), &pcm));
            const int64_t start = (static_cast<int64_t>(k) * c.spb - c.enc_delay - d.delay_frames()) * 2;
            for (size_t i = 0; i < pcm.size() / 2; i++) {
                const int64_t pos = start + static_cast<int64_t>(i);
                if (pos >= 0 && pos < static_cast<int64_t>(heard.size()))
                    heard[static_cast<size_t>(pos)] = sample(pcm, i);
            }
            at += 4 + n;
            packets++;
        }
        CHECK_EQ(d.delay_frames(), c.dec_delay);
        int best_lag = 0;
        double best = -1e300;
        for (int lag = -4000; lag <= 4000; lag++) {
            double s = 0;
            for (uint32_t i = 9600; i < 43200; i += 3)
                s += static_cast<double>(src[2 * i]) * heard[2 * (i + lag)];
            if (s > best) {
                best = s;
                best_lag = lag;
            }
        }
        double sig = 0, noise = 0;
        for (size_t i = 2 * 57600; i < 2 * 134400; i++) {
            const double r = src[i], e = heard[i] - r;
            sig += r * r;
            noise += e * e;
        }
        const double q = 10 * std::log10(sig / noise);
        std::printf("%-14s %zu packets, decoder delay %u, lag %d, tones %.1f dB\n", c.name, packets, d.delay_frames(),
                    best_lag, q);
        CHECK(best_lag >= -1 && best_lag <= 1);
        CHECK(q > c.min_snr);
    }
}

// what tests/data/audio/README.md says the ffmpeg vectors were made from
std::vector<int16_t> ffmpeg_source()
{
    std::vector<int16_t> s;
    double ph = 0;
    for (int i = 0; i < 48000 * 2; i++) {
        const double t = i / 48000.0;
        double l = 0.5 * std::sin(2 * std::numbers::pi * 440 * t), r = 0.5 * std::sin(2 * std::numbers::pi * 1000 * t);
        if (i < 24000) {
            ph += 2 * std::numbers::pi * (200 + 7600 * t);
            l = r = 0.5 * std::sin(ph / 48000);
        }
        s.push_back(static_cast<int16_t>(l * 32767));
        s.push_back(static_cast<int16_t>(r * 32767));
    }
    return s;
}

// another encoder (ffmpeg's AAC, LAME): the tones come back, wherever the
// encoder put its priming
double ffmpeg_vector_snr(const Bytes& pcm)
{
    const auto src = ffmpeg_source();
    const size_t n = pcm.size() / 2;
    int best_lag = 0;
    double best = -1e300;
    for (int lag = 0; lag <= 4000; lag++) {  // on the sweep: 0.1..0.45 s
        double s = 0;
        for (size_t i = 4800; i < 21600 && 2 * (i + lag) + 1 < n; i += 3)
            s += static_cast<double>(src[2 * i]) * sample(pcm, 2 * (i + lag));
        if (s > best) {
            best = s;
            best_lag = lag;
        }
    }
    double sig = 0, noise = 0;
    for (size_t i = 2 * 33600; i < 2 * 91200 && i + 2 * best_lag < n; i++) {  // 0.7..1.9 s
        const double r = src[i], d = sample(pcm, i + 2 * best_lag) - r;
        sig += r * r;
        noise += d * d;
    }
    std::printf("  priming %d frames, tones %.1f dB\n", best_lag, 10 * std::log10(sig / noise));
    return 10 * std::log10(sig / noise);
}

void test_ffmpeg_lib_vectors()
{
#if URDPC_AAC
    // AAC in ADTS: the headers off, one access unit per packet, as on the wire
    const Bytes adts = read_file("ff_aac.adts");
    AudioDecoder aac(lib_format(kWaveFormatAac));
    Bytes pcm;
    size_t units = 0;
    for (size_t at = 0; at + 7 <= adts.size();) {
        CHECK(adts[at] == 0xFF && (adts[at + 1] & 0xF0) == 0xF0);
        const size_t len = ((adts[at + 3] & 3u) << 11) | (adts[at + 4] << 3) | (adts[at + 5] >> 5);
        const size_t head = adts[at + 1] & 1 ? 7 : 9;  // protection absent: no CRC
        CHECK(len > head && at + len <= adts.size());
        if (len <= head || at + len > adts.size())
            break;
        CHECK(aac.decode(ByteView(adts).subspan(at + head, len - head), &pcm));
        at += len;
        units++;
    }
    std::printf("ffmpeg aac: %zu units -> %zu frames\n", units, pcm.size() / 4);
    CHECK(ffmpeg_vector_snr(pcm) > 30);
#endif
    // MP3 (LAME), the whole file in one go: several frames per packet
    const Bytes mp3 = read_file("ff_mp3.mp3");
    AudioDecoder m(lib_format(kWaveFormatMp3));
    Bytes pcm2;
    CHECK(m.decode(mp3, &pcm2));
    std::printf("ffmpeg mp3 (lame): %zu bytes -> %zu frames\n", mp3.size(), pcm2.size() / 4);
    CHECK(ffmpeg_vector_snr(pcm2) > 30);
}

#if URDPC_AAC
// the Wave2 time of decoded sound: earlier by the decoder's delay
void test_rdpsnd_decoder_delay()
{
    const Bytes b = read_file("urdp_aac.pkts");
    std::vector<SoundBlock> blocks;
    RdpsndClient::Handlers h;
    h.on_sound = [&](const SoundBlock& s) {
        blocks.push_back(s);
        return 0u;
    };
    RdpsndClient c(std::move(h));
    RdpsndServerFormats sf;
    sf.version = 8;
    sf.formats = {lib_format(kWaveFormatAac)};
    std::vector<Bytes> out;
    CHECK(c.receive(rdpsnd_server_formats(sf), &out));
    const uint32_t n0 = le(b, 0, 4), n1 = le(b, 4 + n0, 4);
    CHECK(c.receive(rdpsnd_wave2(1, 0, 1, 50'000'000, ByteView(b).subspan(4, n0)), &out));
    CHECK(c.receive(rdpsnd_wave2(2, 0, 2, 5, ByteView(b).subspan(8 + n0, n1)), &out));
    CHECK(blocks.size() == 2);
    if (blocks.size() == 2) {
        // 1024 frames at 48 kHz: 21 ms; across midnight too
        CHECK(blocks[0].audio_timestamp == 50'000'000u - 21);
        CHECK(blocks[1].audio_timestamp == 86'400'000u - 16);
        CHECK(blocks[0].format && blocks[0].format->tag == kWaveFormatPcm && blocks[0].format->bits == 16);
    }
}

#endif

#if !URDPC_AAC
// built without FDK AAC: AAC is neither taken (so not offered) nor decoded
void test_no_aac()
{
    const AudioFormat f = lib_format(kWaveFormatAac);
    Bytes out;
    CHECK(!audio_codec_of(f));
    CHECK(!audio_decode(f, Bytes(4096), &out));
    CHECK(!AudioDecoder(f).ok());
}
#endif

}  // namespace

int main()
{
    test_ffmpeg_vectors();
    test_server_vectors();
    test_partial_blocks();
    test_formats_refused();
    test_codec_names();
    test_rdpsnd_decodes();
    test_server_packets();
    test_ffmpeg_lib_vectors();
#if URDPC_AAC
    test_rdpsnd_decoder_delay();
#else
    test_no_aac();
#endif
    return test::result();
}
