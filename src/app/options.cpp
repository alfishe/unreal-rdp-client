// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/options.h"
#include "app/utf8_env.h"

#include "app/quality.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>

#if !defined(_WIN32)
#include <termios.h>
#include <unistd.h>
#endif

namespace urdpc {

bool parse_script(const std::string& s, std::vector<Action>* out)
{
    size_t pos = 0;
    while (pos < s.size()) {
        size_t end = s.find(',', pos);
        if (end == std::string::npos)
            end = s.size();
        const std::string item = s.substr(pos, end - pos);
        pos = end + 1;
        const size_t colon = item.find(':');
        if (colon == std::string::npos)
            return false;
        Action a;
        a.at_ms = static_cast<uint64_t>(std::atof(item.substr(0, colon).c_str()) * 1000);
        a.what = item.substr(colon + 1);
        const size_t eq = a.what.find('=');
        if (eq != std::string::npos) {
            a.arg = a.what.substr(eq + 1);
            a.what.resize(eq);
        }
        if (a.what != "size" && a.what != "fullscreen" && a.what != "window" && a.what != "snapshot" && a.what != "quit" &&
            a.what != "latency" && a.what != "latency-move")
            return false;
        out->push_back(a);
    }
    return true;
}

bool read_password(const std::string& prompt, std::string* out)
{
#if defined(_WIN32)
    (void)prompt;
    (void)out;
    return false;
#else
    if (!isatty(STDIN_FILENO))
        return false;
    std::fprintf(stderr, "%s", prompt.c_str());
    std::fflush(stderr);
    termios old{};
    const bool have = tcgetattr(STDIN_FILENO, &old) == 0;
    if (have) {
        termios quiet = old;
        quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
    }
    const bool ok = static_cast<bool>(std::getline(std::cin, *out));
    if (have)
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
    std::fprintf(stderr, "\n");
    return ok;
#endif
}

void usage()
{
    std::fprintf(stderr,
                 "usage: urdpc [options] HOST[:PORT]\n"
                 "       urdpc           the saved connections (a window)\n"
                 "  -u USER, -p PASSWORD, -d DOMAIN   credentials (also URDPC_PASSWORD);\n"
                 "                  without a password: a remembered one, else the login\n"
                 "                  form (or the terminal where there is no form)\n"
                 "  -s WxH          initial window size in points\n"
                 "  -f              start in full screen\n"
                 "  --stretch       fill the window when scaling, ignoring the aspect ratio\n"
                 "  --integer-scale  scale the desktop to a whole number of pixels only, black\n"
                 "                  around it (every pixel as wide as the others)\n"
                 "  --scale-filter nearest|sharp|linear  how a surface the server shows larger\n"
                 "                  than it is gets enlarged: nearest pixel (the default), the\n"
                 "                  same with edges smoothed where the scale is not whole, or\n"
                 "                  smooth\n"
                 "  --window-filter nearest|sharp|linear  the same for the desktop scaled up to\n"
                 "                  the window (linear)\n"
                 "  --no-resize     never ask the server to change the desktop size; always scale\n"
                 "  --no-vsync      present at once, not in step with the display refresh\n"
                 "  --no-present-pace  with vsync, present every picture as it comes, even\n"
                 "                  faster than the display refresh (blocks input meanwhile)\n"
                 "  --presenter native|layers|render|sdl  present with the platform's own API\n"
                 "                  (default where there is one): native is its best way,\n"
                 "                  layers hands the pictures to the system compositor as\n"
                 "                  they are (macOS: Core Animation), render draws them with\n"
                 "                  the GPU (macOS: Metal); sdl: SDL's renderer\n"
                 "                  (less latency, but tearing)\n"
                 "  --trust-any-cert  accept any server certificate (also trust-any-certificate\n"
                 "                  = true in urdpc.conf); --verify-cert to check after all\n"
                 "  --known-hosts FILE  certificates seen before (CONFIG_DIR/known_hosts)\n"
                 "  --config FILE   settings (CONFIG_DIR/urdpc.conf)\n"
                 "  --no-clipboard  do not share the clipboard with the server\n"
                 "  --clip-cache DIR  where files copied on the server are stored for pasting\n"
                 "                  here (~/Library/Caches/urdpc/clipboard on macOS,\n"
                 "                  ~/.cache/urdpc/clipboard elsewhere)\n"
                 "  --no-audio      no sound (the server is asked not to send any)\n"
                 "  --av-sync       show each picture with its sound (adds the sound's delay,\n"
                 "                  ~50 ms); default: as soon as decoded (--no-av-sync)\n"
                 "  --audio-latency MS  output delay the system does not report (Bluetooth...),\n"
                 "                  -500..500\n"
                 "  --audio-prebuffer MS  sound collected before playing starts (40, 10..500)\n"
                 "  --audio-max MS  more queued than this (after a burst): dropped back to the\n"
                 "                  prebuffer (60, 20..1000; at least the prebuffer + 10); with\n"
                 "                  uneven sound the limit grows with its spread, up to 150\n"
                 "  --audio-device-frames N  the output's buffer in frames (256, 16..8192; 0:\n"
                 "                  the system's default, 1024 on macOS)\n"
                 "  --audio-codecs LIST  sound formats to offer, comma separated: pcm, alaw,\n"
                 "                  mulaw, ima-adpcm, ms-adpcm, mp3, opus, aac (aac only in\n"
                 "                  builds with URDPC_FDK_AAC); the server picks; default:\n"
                 "                  the --quality preset's\n"
                 "  --ack-on-present  acknowledge frames once shown, not once decoded (the\n"
                 "                  server then slows down while pictures wait for their sound)\n"
                 "  --refresh HZ    the refresh rate asked for the server's monitor, 1..999, or\n"
                 "                  auto: this display's (auto; unreal-rdp servers; animations\n"
                 "                  move evenly when it matches the display)\n"
                 "  --quality Q     what is offered the server: ultimate (full colour, AVC444\n"
                 "                  where it can be shown here, and PCM sound; the default),\n"
                 "                  high (4:2:0, compressed sound); --audio-codecs overrides\n"
                 "                  the sound\n"
                 "  --no-qoe        do not tell the server how long frames take here (QoE\n"
                 "                  frame acknowledgements)\n"
                 "  --decoder D     H.264 decoder: auto (the hardware one where there is one),\n"
                 "                  hw, sw (on the CPU: FFmpeg's where urdpc-lavc is, else OpenH264),\n"
                 "                  sw-c (OpenH264 without its SIMD routines)\n"
                 "  --decode-threads N  threads that decode the surfaces side by side (auto:\n"
                 "                  up to 4 from the CPU count; 0: on the network thread)\n"
                 "  --no-sw-zero-copy  the software decoder copies each picture out of its\n"
                 "                  own buffers (A/B tests; by default they are shown as they are)\n"


                 "  --dump-h264 FILE  write the received H.264 stream to FILE (for decoder\n"
                 "                  benchmarks: urdpc-decode-bench)\n"
                 "  --video-range R  how to read the video's values: auto (the stream's tag;\n"
                 "                  full without one, as RDP has it), full, limited\n"
                 "  --trace         log every protocol frame\n"
                 "  --stats         print frame rate, bitrate and decode time every second\n"
                 "  --script S      scripted actions for tests, SECONDS:ACTION[,...]: size=WxH,\n"
                 "                  fullscreen, window, snapshot=FILE.bmp, quit\n"
                 "keys: Ctrl+Alt+Enter toggles full screen\n");
}

std::string target_label(const Options& o)
{
    const bool v6 = o.host.find(':') != std::string::npos;
    return (v6 ? "[" + o.host + "]" : o.host) + ":" + std::to_string(o.port);
}

bool parse_options(int argc, const char* const* argv, Options* o)
{
    if (const auto p = env_utf8("URDPC_PASSWORD"))
        o->password = *p;
    std::string target;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == "-u" || a == "-p" || a == "-d" || a == "-s") {
            const char* v = next();
            if (!v)
                return false;
            if (a == "-u")
                o->user = v;
            else if (a == "-p")
                o->password = v;
            else if (a == "-d")
                o->domain = v;
            else if (std::sscanf(v, "%dx%d", &o->width, &o->height) != 2 || o->width < 100 || o->height < 100)
                return false;
        } else if (a == "-f") {
            o->fullscreen = true;
        } else if (a == "--stretch") {
            o->stretch = true;
        } else if (a == "--integer-scale") {
            o->integer_scale = true;
        } else if (a == "--scale-filter" || a == "--window-filter") {
            const char* v = next();
            const std::string f = v ? v : "";
            if (f != "nearest" && f != "sharp" && f != "linear")
                return false;
            (a == "--scale-filter" ? o->scale_filter : o->window_filter) =
                f == "nearest" ? ScaleFilter::Nearest : f == "sharp" ? ScaleFilter::Sharp : ScaleFilter::Linear;
        } else if (a == "--no-resize") {
            o->remote_resize = false;
        } else if (a == "--vsync") {
            o->vsync = true;
        } else if (a == "--no-vsync") {
            o->vsync = false;
        } else if (a == "--no-present-pace") {
            o->present_pace = false;
        } else if (a == "--presenter") {
            const char* v = next();
            const std::string p = v ? v : "";
            if (p != "native" && p != "layers" && p != "render" && p != "sdl")
                return false;
            o->native_presenter = p != "sdl";
            o->native_mode = p == "layers" ? NativeMode::Layers : p == "render" ? NativeMode::Render : NativeMode::Auto;
        } else if (a == "--trust-any-cert") {
            o->trust_any_cert = true;
        } else if (a == "--verify-cert") {
            o->trust_any_cert = false;
        } else if (a == "--known-hosts" || a == "--config") {
            const char* v = next();
            if (!v)
                return false;
            (a == "--config" ? o->config : o->known_hosts) = v;
        } else if (a == "--ack-on-present") {
            o->ack_on_present = true;
        } else if (a == "--no-qoe") {
            o->qoe = false;
        } else if (a == "--video-range") {
            const char* v = next();
            if (!v)
                return false;
            const std::string r = v;
            if (r == "auto")
                o->video_range = VideoRange::Auto;
            else if (r == "full")
                o->video_range = VideoRange::Full;
            else if (r == "limited")
                o->video_range = VideoRange::Limited;
            else
                return false;
        } else if (a == "--dump-h264") {
            const char* v = next();
            if (!v || !*v)
                return false;
            o->dump_h264 = v;
        } else if (a == "--decode-threads") {
            const char* v = next();
            if (!v)
                return false;
            if (std::string(v) == "auto") {
                o->decode_threads = -1;
            } else {
                char* end = nullptr;
                const long n = std::strtol(v, &end, 10);
                if (!*v || *end || n < 0 || n > 64)
                    return false;
                o->decode_threads = static_cast<int>(n);
            }
        } else if (a == "--decoder") {
            const char* v = next();
            if (!v)
                return false;
            const std::string d = v;
            if (d == "auto")
                o->decoder = DecoderChoice::Auto;
            else if (d == "hw")
                o->decoder = DecoderChoice::Hardware;
            else if (d == "sw")
                o->decoder = DecoderChoice::Software;
            else if (d == "sw-c")
                o->decoder = DecoderChoice::SoftwareC;
            else
                return false;
        } else if (a == "--no-sw-zero-copy") {
            o->sw_zero_copy = false;

        } else if (a == "--no-clipboard") {
            o->clipboard = false;
        } else if (a == "--clip-cache") {
            const char* v = next();
            if (!v || !*v)
                return false;
            o->clip_cache = v;
        } else if (a == "--no-audio") {
            o->audio = false;
        } else if (a == "--no-av-sync") {
            o->av_sync = false;
        } else if (a == "--av-sync") {
            o->av_sync = true;
        } else if (a == "--refresh") {
            const char* v = next();
            if (!v || !*v)
                return false;
            if (std::string(v) == "auto") {
                o->refresh = 0;
            } else {
                char* end = nullptr;
                const long n = std::strtol(v, &end, 10);
                if (*end || n < 1 || n > 999)
                    return false;
                o->refresh = static_cast<uint32_t>(n);
            }
        } else if (a == "--quality") {
            const char* v = next();
            if (!v || !quality_preset(v))
                return false;
            o->quality = v;
        } else if (a == "--audio-codecs") {
            const char* v = next();
            const auto l = v ? parse_audio_codecs(v) : std::nullopt;
            if (!l)
                return false;
            o->audio_codecs = *l;
            o->audio_codecs_given = true;
        } else if (a == "--audio-max" || a == "--audio-device-frames") {
            const char* v = next();
            if (!v || !*v)
                return false;
            char* end = nullptr;
            const long n = std::strtol(v, &end, 10);
            if (*end)
                return false;
            if (a == "--audio-max") {
                if (n < 20 || n > 1000)
                    return false;
                o->audio_max_ms = static_cast<int>(n);
            } else {
                if (n != 0 && (n < 16 || n > 8192))
                    return false;
                o->audio_device_frames = static_cast<int>(n);
            }
        } else if (a == "--audio-latency" || a == "--audio-prebuffer") {
            const char* v = next();
            if (!v)
                return false;
            char* end = nullptr;
            const long ms = std::strtol(v, &end, 10);
            if (!*v || *end)
                return false;
            if (a == "--audio-latency") {
                if (ms < -500 || ms > 500)
                    return false;
                o->audio_latency_ms = static_cast<int>(ms);
            } else {
                if (ms < 10 || ms > 500)
                    return false;
                o->audio_prebuffer_ms = static_cast<int>(ms);
            }
        } else if (a == "--trace") {
            o->trace = true;
        } else if (a == "--stats") {
            o->stats = true;
        } else if (a == "--script") {
            const char* v = next();
            if (!v)
                return false;
            o->script = v;
        } else if (!a.empty() && a[0] != '-' && target.empty()) {
            target = a;
        } else {
            return false;
        }
    }
    std::vector<Action> check;
    if (target.empty() || !parse_script(o->script, &check))
        return false;
    const auto colon = target.rfind(':');
    if (colon != std::string::npos && target.find(':') == colon) {
        const int port = std::atoi(target.c_str() + colon + 1);
        if (port <= 0 || port > 65535)
            return false;
        o->port = static_cast<uint16_t>(port);
        target.resize(colon);
    }
    o->host = target;
    return !o->host.empty();
}

}  // namespace urdpc
