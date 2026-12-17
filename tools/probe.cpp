// SPDX-License-Identifier: GPL-3.0-or-later
// urdpc-probe: connects, receives the graphics pipeline without decoding,
// acknowledges every frame at once and reports what arrives. Measures what
// the server and the network deliver when the client is never the limit.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "app/known_hosts.h"
#include "client/native_connection.h"
#include "proto/clip_formats.h"
#include "proto/cliprdr.h"
#include "proto/fastpath.h"
#ifdef URDPC_PROBE_DECODE
#include "app/video_decoder.h"
#endif

using namespace urdpc;

namespace {

uint64_t now_ns()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// Milliseconds since midnight, local or UTC.
int64_t ms_of_day(bool utc)
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    utc ? gmtime_s(&tm, &t) : localtime_s(&tm, &t);
#else
    utc ? gmtime_r(&t, &tm) : localtime_r(&t, &tm);
#endif
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    return (static_cast<int64_t>(tm.tm_hour) * 3600 + tm.tm_min * 60 + tm.tm_sec) * 1000 + ms;
}

// StartFrame timestamp: hours << 22 | minutes << 16 | seconds << 10 | ms
int64_t stamp_ms(uint32_t ts)
{
    return (static_cast<int64_t>(ts >> 22) * 3600 + ((ts >> 16) & 0x3F) * 60 + ((ts >> 10) & 0x3F)) * 1000 +
           (ts & 0x3FF);
}

double pct(std::vector<double> v, double p)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size())))];
}

// --mouse FILE: one event per line, "MS move|down|up X Y", MS milliseconds
// after the session became active; down and up are the left button.
// '#' starts a comment.
struct MouseStep
{
    uint64_t at_ms = 0;
    uint16_t flags = 0;
    uint16_t x = 0, y = 0;
};

bool read_mouse_script(const std::string& path, std::vector<MouseStep>* out)
{
    std::ifstream in(path);
    if (!in)
        return false;
    std::string line;
    while (std::getline(in, line)) {
        line = line.substr(0, line.find('#'));
        unsigned long long ms = 0;
        char what[8] = {};
        unsigned x = 0, y = 0;
        const int n = std::sscanf(line.c_str(), "%llu %7s %u %u", &ms, what, &x, &y);
        if (n <= 0)
            continue;
        if (n != 4 || x > 65535 || y > 65535)
            return false;
        MouseStep m{ms, 0, static_cast<uint16_t>(x), static_cast<uint16_t>(y)};
        const std::string w = what;
        if (w == "move")
            m.flags = kPtrMove;
        else if (w == "down")
            m.flags = kPtrDown | kPtrButton1;
        else if (w == "up")
            m.flags = kPtrButton1;
        else
            return false;
        out->push_back(m);
    }
    return true;
}

// --resize "MS:WxH,...": desktop sizes to ask for, MS milliseconds after
// the server opened display control.
struct ResizeStep
{
    uint64_t at_ms = 0;
    uint32_t width = 0, height = 0;
};

bool parse_resizes(const std::string& spec, std::vector<ResizeStep>* out)
{
    size_t pos = 0;
    while (pos < spec.size()) {
        const size_t end = std::min(spec.find(',', pos), spec.size());
        const std::string item = spec.substr(pos, end - pos);
        unsigned long long ms = 0;
        unsigned w = 0, h = 0;
        char tail = 0;
        if (std::sscanf(item.c_str(), "%llu:%ux%u%c", &ms, &w, &h, &tail) != 3)
            return false;
        out->push_back({ms, w, h});
        pos = end + 1;
    }
    return !out->empty();
}

std::optional<ClipKind> clip_kind_by_name(const std::string& n)
{
    for (ClipKind k : {ClipKind::Text, ClipKind::Html, ClipKind::Rtf, ClipKind::Image, ClipKind::Files})
        if (n == clip_kind_name(k))
            return k;
    return std::nullopt;
}

std::optional<std::string> read_whole(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(f), {});
}

// --clip-put files: the entries below these paths, depth first, and where
// each is on disk
bool list_files(const std::string& abs, const std::string& rel, std::vector<ClipFile>* files,
                std::vector<std::string>* where)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p(std::u8string(abs.begin(), abs.end()));
    const fs::file_status st = fs::symlink_status(p, ec);
    if (ec)
        return false;
    const auto safe = clip_safe_relative_path(rel);
    if (!safe)
        return false;
    ClipFile f;
    f.path = *safe;
    const auto t = fs::last_write_time(p, ec);
    // the file clock's epoch differs by library: through the two clocks' now
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
        (t - fs::file_time_type::clock::now() + std::chrono::system_clock::now()).time_since_epoch());
    f.write_time = ec ? 0 : clip_unix_to_filetime(secs.count());
    if (st.type() == fs::file_type::directory) {
        f.directory = true;
        files->push_back(f);
        where->push_back(abs);
        std::vector<std::string> names;
        for (const auto& e : fs::directory_iterator(p, ec)) {
            const std::u8string n = e.path().filename().u8string();
            names.emplace_back(n.begin(), n.end());
        }
        if (ec)
            return false;
        std::sort(names.begin(), names.end());
        for (const auto& n : names)
            if (!list_files(abs + "/" + n, *safe + "/" + n, files, where))
                return false;
        return true;
    }
    if (st.type() != fs::file_type::regular)
        return true;  // links and others: left out
    f.size = fs::file_size(p, ec);
    f.has_size = true;
    files->push_back(f);
    where->push_back(abs);
    return true;
}

struct Probe : ClientEvents
{
    bool verbose = false;
    std::string dump_dir;
    // per surface: the AVC420 stream, or AVC444's main view (YUV420 of the
    // picture, surface-N.h264) and its auxiliary view (aux-N.h264: out of
    // the way of a surface-*.h264 glob)
    std::map<uint16_t, std::unique_ptr<std::ofstream>> dumps, aux_dumps, both_dumps;
    // with --dump-h264: one line per frame, "FRAME_ID SURFACE..." for the
    // surfaces whose surface-N.h264 got a picture in it, to put the pictures
    // of the separately dumped streams back together
    std::unique_ptr<std::ofstream> frame_log;
    std::unique_ptr<std::ofstream> frame_times;  // "FRAME_ID MS_OF_DAY", the server's stamp
    std::string frame_surfaces;

    // --decode: every picture goes through the platform decoder as in
    // urdpc, here without a window; a frame is acknowledged once decoded.
    // Times are per frame (all its surfaces), on the receiving thread like
    // urdpc, so a decoder that cannot keep up lowers the frame rate.
    bool decode = false;
#ifdef URDPC_PROBE_DECODE
    std::map<uint16_t, std::unique_ptr<VideoDecoder>> decoders;
#endif
    uint64_t frame_decode_ns = 0;
    uint64_t decode_errors = 0, decoded = 0;
    std::vector<double> decode_ms, period_decode;

    // --audio FILE: the sound as a WAV file, and FILE.blocks: per block
    // "MS_OF_DAY FRAMES RATE" (the Wave2 stamp; "-" without one)
    std::string audio_path;
    std::unique_ptr<std::ofstream> audio_wav, audio_blocks;
    uint64_t audio_bytes = 0;
    AudioFormat audio_format;
    uint64_t audio_count = 0;

    uint64_t start_ns = 0;
    std::atomic<bool> active{false};
    std::atomic<bool> display_control{false};
    // --ack-hz: acknowledge at that rate, all frames since the last time
    // together, like a client that acknowledges what it showed at the
    // display refresh; 0 = every frame at once
    double ack_hz = 0;
    // QoE: frames count as on screen once acknowledged, plus this (tests)
    uint32_t qoe_render_ms = 0;
    std::mutex ack_mx;
    std::vector<uint32_t> unacked;
    uint64_t period_start = 0;
    uint64_t frames = 0, period_frames = 0;
    uint64_t bytes = 0, period_bytes = 0;
    uint64_t pointer_events = 0;
    uint64_t frame_bytes = 0;
    int surfaces = 0;
    bool utc = false;
    bool clock_checked = false;
    std::vector<double> latency_ms, period_latency;
    uint32_t cur_stamp = 0;

    // --clip-put KIND:PATH, --clip-get KIND:OUT
    NativeConnection* conn = nullptr;
    std::optional<ClipData> put;
    std::vector<std::string> put_where;  // files: on disk, by index
    std::optional<ClipKind> get_kind;
    std::string get_out;
    bool get_asked = false;
    std::atomic<int> get_result{0};  // 0 waiting, 1 done, -1 failed
    bool clip_stop = false;          // stop once the get is done
    // --clip-clear-after: the clipboard emptied that long after it is ready
    int clear_after_ms = 0;
    std::thread clearer;
    std::atomic<bool> ending{false};
    // files being fetched
    std::vector<ClipFile> get_files;
    size_t get_index = 0;
    uint64_t get_offset = 0;
    std::FILE* get_file = nullptr;
    uint32_t get_stream = 0;

    void close_get_file()
    {
        if (get_file)
            std::fclose(get_file);
        get_file = nullptr;
    }

    // makes a directory (one already there will do); false on failure
    static bool make_dir(const std::string& path)
    {
        std::error_code ec;
        const std::filesystem::path p(std::u8string(path.begin(), path.end()));
        std::filesystem::create_directory(p, ec);
        return !ec && std::filesystem::is_directory(std::filesystem::symlink_status(p, ec));
    }

    void clip_finish(bool ok)
    {
        close_get_file();
        get_result = ok ? 1 : -1;
        std::printf("clip: get %s %s\n", get_kind ? clip_kind_name(*get_kind) : "?", ok ? "ok" : "failed");
        std::fflush(stdout);
        if (clip_stop && conn)
            conn->stop();
    }

    void on_clip_ready() override
    {
        std::printf("clip: ready\n");
        if (put) {
            const ClipKind k = put->kind;
            conn->post([k](RdpClient& c) { c.clip_local_changed({k}); });
        }
        if (clear_after_ms > 0 && !clearer.joinable())
            clearer = std::thread([this] {
                for (int t = 0; t < clear_after_ms && !ending; t += 50)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                if (ending)
                    return;
                conn->post([this](RdpClient& c) {
                    put.reset();
                    c.clip_local_changed({});
                    std::printf("clip: cleared\n");
                    std::fflush(stdout);
                });
            });
    }

    void on_clip_remote_formats(const std::vector<ClipKind>& kinds) override
    {
        std::string s;
        for (ClipKind k : kinds)
            s += std::string(" ") + clip_kind_name(k);
        std::printf("clip: remote has%s\n", s.empty() ? " nothing" : s.c_str());
        std::fflush(stdout);
        if (get_kind && !get_asked && std::find(kinds.begin(), kinds.end(), *get_kind) != kinds.end()) {
            get_asked = true;
            const ClipKind k = *get_kind;
            conn->post([this, k](RdpClient& c) {
                if (!c.clip_request(k))
                    clip_finish(false);
            });
        }
    }

    void on_clip_data_request(uint64_t serial, ClipKind kind) override
    {
        std::printf("clip: server asks for %s\n", clip_kind_name(kind));
        std::optional<ClipData> d;
        if (put && put->kind == kind)
            d = put;
        conn->post([serial, d](RdpClient& c) { c.clip_provide(serial, d); });
    }

    void on_clip_file_contents_request(const FileContentsRequest& r) override
    {
        std::optional<Bytes> out;
        if (r.index < put_where.size() && put && put->kind == ClipKind::Files && !put->files[r.index].directory) {
            const std::string& w = put_where[r.index];
            std::ifstream in(std::filesystem::path(std::u8string(w.begin(), w.end())), std::ios::binary | std::ios::ate);
            if (in) {
                const auto size = static_cast<uint64_t>(in.tellg());
                if (r.flags & kFileContentsSize) {
                    Bytes b(8);
                    for (int i = 0; i < 8; i++)
                        b[static_cast<size_t>(i)] = static_cast<uint8_t>(size >> (8 * i));
                    out = b;
                } else {
                    Bytes b(std::min<uint32_t>(r.requested, 16u << 20));
                    size_t n = 0;
                    if (r.position < size) {
                        in.seekg(static_cast<std::streamoff>(r.position));
                        in.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(b.size()));
                        n = static_cast<size_t>(in.gcount());
                    }
                    b.resize(n);
                    out = b;
                }
            }
        }
        const uint32_t id = r.stream_id;
        conn->post([id, out](RdpClient& c) { c.clip_provide_file_contents(id, out); });
    }

    // the next file with contents, creating directories and empty files on
    // the way; false on failure
    bool next_file(RdpClient& c)
    {
        while (get_index < get_files.size()) {
            const ClipFile& f = get_files[get_index];
            const std::string path = get_out + "/" + f.path;
            if (f.directory) {
                if (!make_dir(path))
                    return false;
                get_index++;
                continue;
            }
            get_file = std::fopen(path.c_str(), "wbx");  // never over something there
            if (!get_file)
                return false;
            if (f.size == 0) {
                close_get_file();
                get_index++;
                continue;
            }
            get_offset = 0;
            ask_chunk(c);
            return true;
        }
        std::printf("clip: got %zu file(s)\n", get_files.size());
        clip_finish(true);
        return true;
    }

    void ask_chunk(RdpClient& c)
    {
        FileContentsRequest r;
        r.stream_id = ++get_stream;
        r.index = static_cast<uint32_t>(get_index);
        r.flags = kFileContentsRange;
        r.position = get_offset;
        r.requested = static_cast<uint32_t>(std::min<uint64_t>(1u << 20, get_files[get_index].size - get_offset));
        c.clip_request_file_contents(r);
    }

    void on_clip_data(uint64_t, std::optional<ClipData> d) override
    {
        if (!d) {
            clip_finish(false);
            return;
        }
        if (d->kind == ClipKind::Files) {
            get_files = d->files;
            get_index = 0;
            if (!make_dir(get_out)) {
                clip_finish(false);
                return;
            }
            conn->post([this](RdpClient& c) {
                if (!next_file(c))
                    clip_finish(false);
            });
            return;
        }
        std::ofstream f(get_out, std::ios::binary);
        if (d->kind == ClipKind::Text || d->kind == ClipKind::Html)
            f << d->text;
        else
            f.write(reinterpret_cast<const char*>(d->bytes.data()), static_cast<std::streamsize>(d->bytes.size()));
        f.close();
        clip_finish(static_cast<bool>(f));
    }

    void on_clip_file_contents(uint32_t stream_id, std::optional<Bytes> data) override
    {
        if (stream_id != get_stream || !get_file)
            return;
        const ClipFile& f = get_files[get_index];
        if (!data || data->empty() || data->size() > f.size - get_offset ||
            std::fwrite(data->data(), 1, data->size(), get_file) != data->size()) {
            clip_finish(false);
            return;
        }
        get_offset += data->size();
        conn->post([this](RdpClient& c) {
            if (get_offset < get_files[get_index].size) {
                ask_chunk(c);
                return;
            }
            close_get_file();
            get_index++;
            if (!next_file(c))
                clip_finish(false);
        });
    }

    void on_log(const std::string& m) override
    {
        if (verbose || m.rfind("error", 0) == 0 || m.rfind("session", 0) == 0 || m.rfind("server", 0) == 0)
            std::fprintf(stderr, "[rdp] %s\n", m.c_str());
    }
    void on_active(uint16_t w, uint16_t h) override
    {
        std::fprintf(stderr, "active: desktop %ux%u\n", w, h);
        start_ns = period_start = now_ns();
        active = true;
    }
    void on_display_control(const DispCaps& c) override
    {
        std::fprintf(stderr, "display control: up to %u monitor(s)\n", c.max_monitors);
        display_control = true;
    }
    void on_gfx_caps(const GfxCapSet& c) override
    {
        std::fprintf(stderr, "gfx caps confirmed: version 0x%08x flags 0x%x\n", c.version, c.flags);
    }
    void on_reset_graphics(const GfxResetGraphics& r) override
    {
        std::fprintf(stderr, "reset graphics %ux%u, %zu monitor(s)\n", r.width, r.height, r.monitors.size());
    }
    void on_create_surface(const GfxCreateSurface& s) override
    {
        surfaces++;
#ifdef URDPC_PROBE_DECODE
        decoders.erase(s.surface);  // a new surface starts a new stream
#endif
        std::fprintf(stderr, "surface %u: %ux%u format 0x%02x\n", s.surface, s.width, s.height, s.pixel_format);
    }
    void on_map_surface(const GfxMapSurfaceToOutput& m) override
    {
        std::fprintf(stderr, "surface %u mapped at %u,%u\n", m.surface, m.x, m.y);
    }
    void on_start_frame(const GfxFrameMarker& f) override
    {
        cur_stamp = f.timestamp;
        frame_bytes = 0;
        frame_decode_ns = 0;
        frame_surfaces.clear();
    }
    void on_wire_to_surface1(const GfxWireToSurface1& w) override
    {
        frame_bytes += w.bitmap.size();
        if (decode && w.codec == kCodecAvc420)
            decode_picture(w);
        if (dump_dir.empty())
            return;
        if (w.codec == kCodecAvc420) {
            if (const auto a = parse_avc420(w.bitmap))
                dump(dumps, w.surface, "surface-", a->bitstream);
        } else if (w.codec == kCodecAvc444 || w.codec == kCodecAvc444v2) {
            // LC 0: main view then auxiliary view, 1: main only, 2: auxiliary only
            if (const auto a = parse_avc444(w.bitmap)) {
                if (a->lc == 2) {
                    dump(aux_dumps, w.surface, "aux-", a->stream1.bitstream, false);
                } else {
                    dump(dumps, w.surface, "surface-", a->stream1.bitstream);
                    if (a->stream2)
                        dump(aux_dumps, w.surface, "aux-", a->stream2->bitstream, false);
                }
            }
        }
    }
    void dump(std::map<uint16_t, std::unique_ptr<std::ofstream>>& files, uint16_t surface, const char* prefix,
              ByteView bitstream, bool main = true)
    {
        auto& f = files[surface];
        if (!f)
            f = std::make_unique<std::ofstream>(dump_dir + "/" + prefix + std::to_string(surface) + ".h264",
                                                std::ios::binary);
        f->write(reinterpret_cast<const char*>(bitstream.data()), static_cast<std::streamsize>(bitstream.size()));
        // both views in the order they came, as the client's one decoder takes them
        auto& b = both_dumps[surface];
        if (!b)
            b = std::make_unique<std::ofstream>(dump_dir + "/both-" + std::to_string(surface) + ".h264",
                                                std::ios::binary);
        b->write(reinterpret_cast<const char*>(bitstream.data()), static_cast<std::streamsize>(bitstream.size()));
        if (main)
            frame_surfaces += " " + std::to_string(surface);
    }
    void decode_picture(const GfxWireToSurface1& w)
    {
        const auto a = parse_avc420(w.bitmap);
        if (!a) {
            decode_errors++;
            return;
        }
#ifdef URDPC_PROBE_DECODE
        auto& d = decoders[w.surface];
        if (!d) {
            std::string err;
            d = make_platform_decoder(&err);
            if (!d) {
                std::fprintf(stderr, "no platform decoder: %s\n", err.c_str());
                std::exit(4);
            }
            if (decoders.size() == 1)
                std::fprintf(stderr, "decoder: %s\n", d->name().c_str());
        }
        const uint64_t t0 = now_ns();
        DecodedPicture p;
        if (!d->decode(a->bitstream, &p))
            decode_errors++;
        else
            decoded++;
        frame_decode_ns += now_ns() - t0;
#endif
    }
    uint32_t on_sound(const SoundBlock& b) override
    {
        if (audio_count++ == 0)
            std::fprintf(stderr, "sound: %s, %u Hz, %u channels, %u bits%s\n",
                         audio_codec_name(audio_codec_of(b.wire_format ? *b.wire_format : *b.format)
                                              .value_or(AudioCodec::Pcm)),
                         b.format->rate, b.format->channels, b.format->bits, b.audio_timestamp ? ", stamped" : "");
        if (audio_path.empty())
            return 0;
        if (!audio_wav) {
            audio_format = *b.format;
            audio_wav = std::make_unique<std::ofstream>(audio_path, std::ios::binary);
            audio_wav->write(std::string(44, '\0').data(), 44);  // header at the end
            audio_blocks = std::make_unique<std::ofstream>(audio_path + ".blocks");
        }
        if (!(*b.format == audio_format))
            return 0;  // one format per file
        audio_wav->write(reinterpret_cast<const char*>(b.data.data()), static_cast<std::streamsize>(b.data.size()));
        audio_bytes += b.data.size();
        if (b.audio_timestamp)
            *audio_blocks << *b.audio_timestamp;
        else
            *audio_blocks << '-';
        *audio_blocks << ' ' << b.data.size() / b.format->block_align << ' ' << b.format->rate << '\n';
        return 0;
    }
    void finish_audio()
    {
        if (!audio_wav)
            return;
        const AudioFormat& f = audio_format;
        Writer w;
        w.bytes("RIFF", 4);
        w.u32le(static_cast<uint32_t>(36 + audio_bytes));
        w.bytes("WAVEfmt ", 8);
        w.u32le(16);
        w.u16le(f.tag);
        w.u16le(f.channels);
        w.u32le(f.rate);
        w.u32le(f.rate * f.block_align);
        w.u16le(f.block_align);
        w.u16le(f.bits);
        w.bytes("data", 4);
        w.u32le(static_cast<uint32_t>(audio_bytes));
        audio_wav->seekp(0);
        audio_wav->write(reinterpret_cast<const char*>(w.data().data()), 44);
        audio_wav.reset();
        audio_blocks.reset();
    }
    bool on_end_frame(uint32_t frame_id) override
    {
        if (!dump_dir.empty()) {
            if (!frame_log)
                frame_log = std::make_unique<std::ofstream>(dump_dir + "/frames.txt");
            *frame_log << frame_id << frame_surfaces << '\n';
            if (!frame_times)
                frame_times = std::make_unique<std::ofstream>(dump_dir + "/frame_times.txt");
            *frame_times << frame_id << ' ' << stamp_ms(cur_stamp) << '\n';
        }
        frames++;
        period_frames++;
        if (decode) {
            const double ms = static_cast<double>(frame_decode_ns) / 1e6;
            decode_ms.push_back(ms);
            period_decode.push_back(ms);
        }
        bytes += frame_bytes;
        period_bytes += frame_bytes;
        if (cur_stamp) {
            if (!clock_checked) {
                // the server clock is local or UTC; take whichever is close
                const int64_t s = stamp_ms(cur_stamp);
                utc = std::llabs(ms_of_day(true) - s) < std::llabs(ms_of_day(false) - s);
                clock_checked = true;
            }
            int64_t d = ms_of_day(utc) - stamp_ms(cur_stamp);
            if (d < -43200000)
                d += 86400000;
            if (d >= -1000 && d < 10000) {
                latency_ms.push_back(static_cast<double>(d));
                period_latency.push_back(static_cast<double>(d));
            }
        }
        const uint64_t now = now_ns();
        if (now - period_start >= 1'000'000'000ULL) {
            const double secs = static_cast<double>(now - period_start) / 1e9;
            std::printf("fps %6.1f  %7.2f Mbit/s  avg frame %6.1f KB  latency p50 %4.0f p95 %4.0f ms",
                        static_cast<double>(period_frames) / secs,
                        static_cast<double>(period_bytes) * 8 / secs / 1e6,
                        period_frames ? static_cast<double>(period_bytes) / static_cast<double>(period_frames) / 1024 : 0.0,
                        pct(period_latency, 0.5), pct(period_latency, 0.95));
            if (decode)
                std::printf("  decode p50 %5.2f p95 %5.2f max %5.2f ms", pct(period_decode, 0.5),
                            pct(period_decode, 0.95), pct(period_decode, 1.0));
            std::printf("\n");
            period_decode.clear();
            std::fflush(stdout);
            period_start = now;
            period_frames = 0;
            period_bytes = 0;
            period_latency.clear();
        }
        if (ack_hz > 0) {
            std::lock_guard lk(ack_mx);
            unacked.push_back(frame_id);
            return false;
        }
        // after the acknowledgement RdpClient sends on return
        conn->post([frame_id, extra = qoe_render_ms](RdpClient& c) { c.frame_rendered(frame_id, c.now_ms() + extra); });
        return true;
    }
    void on_pointer(const PointerEvent& p) override
    {
        pointer_events++;
        if (verbose && p.kind == PointerEvent::Kind::Shape)
            std::fprintf(stderr, "pointer shape %ux%u hot %u,%u\n", p.width, p.height, p.hot_x, p.hot_y);
    }
};

void usage()
{
    std::fprintf(stderr,
                 "usage: urdpc-probe [options] HOST[:PORT]\n"
                 "  -u USER        user name\n"
                 "  -p PASSWORD    password\n"
                 "  -s WxH         desktop size (1920x1080)\n"
                 "  -t SECONDS     run time, 0 = until the server disconnects (10)\n"
                 "  --dump-h264 DIR  write the H.264 stream of every surface to DIR (AVC444:\n"
                 "                   the main view, the auxiliary one to aux-N.h264, both in the\n"
                 "                   order they came to both-N.h264), and\n"
                 "                   DIR/frames.txt: per frame its id and surfaces\n"
                 "                   DIR/frame_times.txt: per frame its id and server time\n"
                 "  --audio FILE   play nothing, but take the sound ([MS-RDPEA]) and write it\n"
                 "                 to FILE (WAV) and FILE.blocks: per block its server time\n"
                 "                 (ms of the day), frames and rate; decoded to PCM\n"
                 "  --audio-codecs LIST  sound formats to offer (pcm,alaw,mulaw,ima-adpcm,\n"
                 "                 ms-adpcm: all)\n"
                 "  --mouse FILE   send the mouse events in FILE: \"MS move|down|up X Y\"\n"
                 "                 per line, MS after the session became active\n"
                 "  --resize MS:WxH[,MS:WxH...]  ask for these desktop sizes, MS after\n"
                 "                 the server opened display control\n"
                 "  --decode       decode every picture with the platform decoder (no\n"
                 "                 window) and print the decode time per frame\n"
                 "  --ack-hz HZ    acknowledge frames HZ times a second, like a client\n"
                 "                 showing them at that display refresh (default: at once)\n"
                 "  --no-qoe       no QoE frame acknowledgements\n"
                 "  --qoe-render-ms MS  QoE: report frames as on screen MS after their\n"
                 "                 acknowledgement (tests the server's accounting)\n"
                 "  --no-avc       do not offer H.264\n"
                 "  --known-hosts FILE  check the server certificate against FILE as urdpc\n"
                 "                 does (default: not checked)\n"
                 "  --trust-any-cert  with --known-hosts: accept any certificate anyway\n"
                 "  --clip-put KIND:PATH  hold PATH on the clipboard as KIND (text, html, rtf:\n"
                 "                 the file's bytes; image: a PNG file; files: PATH[,PATH...],\n"
                 "                 directories with what is below them)\n"
                 "  --clip-get KIND:OUT  once the server's clipboard has KIND, fetch it to\n"
                 "                 OUT (files: into the directory OUT); \"clip: get KIND ok\"\n"
                 "  --clip-stop    end once the --clip-get is done (exit 4 if it failed)\n"
                 "  --clip-clear-after SECONDS  empty the clipboard SECONDS after it is ready\n"
                 "  --no-clipboard no clipboard channel\n"
                 "  -v             verbose\n"
                 "  --trace        log every frame in and out\n");
}

}  // namespace

int main(int argc, char** argv)
{
    // the scripts wait for lines like "clip: ready" in a file: no lines held back
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    ClientConfig cfg;
    cfg.user = "probe";
    std::string target;
    double seconds = 10;
    Probe probe;
    std::vector<MouseStep> mouse;
    std::vector<ResizeStep> resizes;
    std::string known_hosts;
    bool trust_any = false;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "-u")
            cfg.user = next();
        else if (a == "-p")
            cfg.password = next();
        else if (a == "-s") {
            const std::string s = next();
            unsigned w = 0, h = 0;
            if (std::sscanf(s.c_str(), "%ux%u", &w, &h) != 2 || w < 200 || h < 200 || w > 8192 || h > 8192) {
                usage();
                return 2;
            }
            cfg.width = static_cast<uint16_t>(w);
            cfg.height = static_cast<uint16_t>(h);
        } else if (a == "-t")
            seconds = std::atof(next().c_str());
        else if (a == "--dump-h264")
            probe.dump_dir = next();
        else if (a == "--audio") {
            probe.audio_path = next();
            cfg.audio = true;
        }
        else if (a == "--audio-codecs") {
            const auto l = parse_audio_codecs(next());
            if (!l) {
                usage();
                return 2;
            }
            cfg.audio_codecs = *l;
        } else if (a == "--mouse") {
            const std::string f = next();
            if (!read_mouse_script(f, &mouse)) {
                std::fprintf(stderr, "bad mouse script %s\n", f.c_str());
                return 2;
            }
        } else if (a == "--resize") {
            if (!parse_resizes(next(), &resizes)) {
                usage();
                return 2;
            }
        } else if (a == "--ack-hz") {
            probe.ack_hz = std::atof(next().c_str());
            if (probe.ack_hz < 0 || probe.ack_hz > 1000) {
                usage();
                return 2;
            }
        } else if (a == "--known-hosts")
            known_hosts = next();
        else if (a == "--trust-any-cert")
            trust_any = true;
        else if (a == "--decode") {
#ifdef URDPC_PROBE_DECODE
            probe.decode = true;
#else
            std::fprintf(stderr, "--decode: no platform decoder in this build\n");
            return 2;
#endif
        } else if (a == "--no-avc")
            cfg.avc = false;
        else if (a == "--clip-put" || a == "--clip-get") {
            const std::string v = next();
            const auto colon = v.find(':');
            const auto kind = colon == std::string::npos ? std::nullopt : clip_kind_by_name(v.substr(0, colon));
            if (!kind) {
                usage();
                return 2;
            }
            const std::string path = v.substr(colon + 1);
            if (a == "--clip-get") {
                probe.get_kind = kind;
                probe.get_out = path;
                continue;
            }
            ClipData d;
            d.kind = *kind;
            if (*kind == ClipKind::Files) {
                size_t pos = 0;
                while (pos <= path.size()) {
                    const size_t comma = std::min(path.find(',', pos), path.size());
                    std::string one = path.substr(pos, comma - pos);
                    while (one.size() > 1 && one.back() == '/')
                        one.pop_back();
                    if (!list_files(one, one.substr(one.rfind('/') + 1), &d.files, &probe.put_where)) {
                        std::fprintf(stderr, "cannot list %s\n", one.c_str());
                        return 2;
                    }
                    pos = comma + 1;
                }
            } else {
                const auto content = read_whole(path);
                if (!content) {
                    std::fprintf(stderr, "cannot read %s\n", path.c_str());
                    return 2;
                }
                if (*kind == ClipKind::Text || *kind == ClipKind::Html)
                    d.text = *content;
                else
                    d.bytes.assign(content->begin(), content->end());
            }
            probe.put = d;
        } else if (a == "--clip-stop")
            probe.clip_stop = true;
        else if (a == "--clip-clear-after") {
            const double v = std::atof(next().c_str());
            if (v <= 0 || v > 3600) {
                std::fprintf(stderr, "--clip-clear-after: 0..3600 s\n");
                return 2;
            }
            probe.clear_after_ms = static_cast<int>(v * 1000);
        }
        else if (a == "--no-clipboard")
            cfg.clipboard = false;
        else if (a == "--no-qoe")
            cfg.qoe = false;
        else if (a == "--qoe-render-ms") {
            const int v = std::atoi(next().c_str());
            if (v < 0 || v > 60000) {
                std::fprintf(stderr, "--qoe-render-ms: 0..60000\n");
                return 2;
            }
            probe.qoe_render_ms = static_cast<uint32_t>(v);
        }
        else if (a == "-v")
            probe.verbose = true;
        else if (a == "--trace") {
            cfg.trace = true;
            probe.verbose = true;
        }
        else if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (!a.empty() && a[0] != '-')
            target = a;
        else {
            usage();
            return 2;
        }
    }
    if (target.empty()) {
        usage();
        return 2;
    }
    if (!probe.dump_dir.empty()) {  // made if missing: else every dump file fails unseen
        std::error_code ec;
        const std::filesystem::path d(std::u8string(probe.dump_dir.begin(), probe.dump_dir.end()));
        std::filesystem::create_directories(d, ec);
        if (!std::filesystem::is_directory(d, ec)) {
            std::fprintf(stderr, "--dump-h264: cannot make the directory %s\n", probe.dump_dir.c_str());
            return 2;
        }
    }
    uint16_t port = 3389;
    std::string host = target;
    const auto colon = target.rfind(':');
    if (colon != std::string::npos && target.find(':') == colon) {
        host = target.substr(0, colon);
        port = static_cast<uint16_t>(std::atoi(target.c_str() + colon + 1));
    }

    NativeConnection conn(cfg, &probe);
    probe.conn = &conn;
    if (!known_hosts.empty())
        conn.set_cert_verifier([&](const std::vector<uint8_t>& sha256, std::string* err) {
            std::string note;
            const bool ok = verify_server_cert(trust_any, KnownHosts(known_hosts), host, port, hex(sha256, ':'), err,
                                               &note);
            if (!note.empty())
                std::fprintf(stderr, "certificate: %s\n", note.c_str());
            return ok;
        });
    std::atomic<bool> done{false};  // the connection ended
    std::thread timer;
    if (seconds > 0)
        timer = std::thread([&] {
            const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
            while (!done && std::chrono::steady_clock::now() < end)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            conn.stop();
        });
    std::thread mouser;
    if (!mouse.empty())
        mouser = std::thread([&] {
            while (!probe.active && !done)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const auto start = std::chrono::steady_clock::now();
            for (const auto& m : mouse) {
                while (!done && std::chrono::steady_clock::now() < start + std::chrono::milliseconds(m.at_ms))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if (done)
                    return;
                InputEvent e;
                e.kind = InputEvent::Kind::Mouse;
                e.pointer_flags = m.flags;
                e.x = m.x;
                e.y = m.y;
                conn.post([e](RdpClient& c) { c.send_input({e}); });
            }
        });
    std::thread resizer;
    if (!resizes.empty())
        resizer = std::thread([&] {
            while (!probe.display_control && !done)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const auto start = std::chrono::steady_clock::now();
            for (const auto& r : resizes) {
                while (!done && std::chrono::steady_clock::now() < start + std::chrono::milliseconds(r.at_ms))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if (done)
                    return;
                conn.post([r](RdpClient& c) {
                    DispMonitor m;
                    m.flags = kDispMonitorPrimary;
                    m.width = r.width;
                    m.height = r.height;
                    std::fprintf(stderr, "asking for %ux%u: %s\n", r.width, r.height,
                                 c.request_layout({m}) ? "sent" : "refused");
                });
            }
        });
    std::thread acker;
    if (probe.ack_hz > 0)
        acker = std::thread([&] {
            const auto period = std::chrono::duration<double>(1.0 / probe.ack_hz);
            auto next = std::chrono::steady_clock::now();
            while (!done) {
                next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(period);
                std::this_thread::sleep_until(next);
                std::vector<uint32_t> ids;
                {
                    std::lock_guard lk(probe.ack_mx);
                    ids.swap(probe.unacked);
                }
                if (!ids.empty())
                    conn.post([ids = std::move(ids), extra = probe.qoe_render_ms](RdpClient& c) {
                        for (const uint32_t id : ids)
                            c.ack_frame(id, 0);
                        for (const uint32_t id : ids)
                            c.frame_rendered(id, c.now_ms() + extra);
                    });
            }
        });
    std::string err;
    const bool ok = conn.run(host, port, &err);
    done = true;
    probe.ending = true;
    if (probe.clearer.joinable())
        probe.clearer.join();
    if (timer.joinable())
        timer.join();
    if (mouser.joinable())
        mouser.join();
    if (resizer.joinable())
        resizer.join();
    if (acker.joinable())
        acker.join();
    probe.finish_audio();
    if (probe.audio_count)
        std::printf("sound: %llu blocks\n", static_cast<unsigned long long>(probe.audio_count));
    if (!conn.tls().cert_sha256().empty())
        std::fprintf(stderr, "TLS %s %s, certificate sha256 %s\n", conn.tls().version().c_str(),
                     conn.tls().cipher().c_str(), hex(conn.tls().cert_sha256()).c_str());
    const double secs = probe.start_ns ? static_cast<double>(now_ns() - probe.start_ns) / 1e9 : 0;
    std::printf("total: %llu frames in %.1f s (%.1f fps), %.1f MB, latency p50 %.0f p95 %.0f max %.0f ms, "
                "%d surface(s), %llu pointer update(s)\n",
                static_cast<unsigned long long>(probe.frames), secs,
                secs > 0 ? static_cast<double>(probe.frames) / secs : 0.0,
                static_cast<double>(probe.bytes) / 1e6, pct(probe.latency_ms, 0.5), pct(probe.latency_ms, 0.95),
                pct(probe.latency_ms, 1.0), probe.surfaces, static_cast<unsigned long long>(probe.pointer_events));
    if (probe.decode)
        std::printf("decode: %llu pictures, %llu error(s), per frame p50 %.2f p95 %.2f p99 %.2f max %.2f ms\n",
                    static_cast<unsigned long long>(probe.decoded), static_cast<unsigned long long>(probe.decode_errors),
                    pct(probe.decode_ms, 0.5), pct(probe.decode_ms, 0.95), pct(probe.decode_ms, 0.99),
                    pct(probe.decode_ms, 1.0));
    if (!ok) {
        std::fprintf(stderr, "failed: %s\n", err.c_str());
        return 1;
    }
    if (probe.get_kind && probe.clip_stop)
        return probe.get_result == 1 ? 0 : 4;
    return probe.frames > 0 || seconds == 0 ? 0 : 3;
}
