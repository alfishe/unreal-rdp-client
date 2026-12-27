// SPDX-License-Identifier: GPL-3.0-or-later
// Command line of the urdpc app.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "app/native_mode.h"
#include "present/scale_filter.h"
#include "app/video_decoder.h"
#include "proto/audio_codec.h"

namespace urdpc {

struct Options
{
    std::string host;
    uint16_t port = 3389;
    std::string user;
    std::string password;
    std::string domain;
    int width = 0;  // window size in points, 0: a default
    int height = 0;
    bool fullscreen = false;
    bool stretch = false;     // scale to the window ignoring the aspect ratio
    bool integer_scale = false;  // to a whole number of window pixels a desktop pixel (--integer-scale)
    // how pictures are enlarged (present/scale_filter.h): surfaces the
    // server itself shows larger than they are, and the desktop in the window
    ScaleFilter scale_filter = ScaleFilter::Nearest;
    ScaleFilter window_filter = ScaleFilter::Linear;
    bool remote_resize = true;
    // Present in step with the display refresh. Without it a full screen
    // window shows parts of two frames at once (tearing), plain to see
    // when the picture flashes from one colour to another.
    bool vsync = true;
    bool present_pace = true;  // with vsync: at most one present per refresh
    // the refresh rate asked for the server's monitor (--refresh), Hz; 0:
    // the display's (auto)
    uint32_t refresh = 0;
    // the quality preset: what is offered the server (--quality,
    // app/quality.h)
    std::string quality = "ultimate";
    bool native_presenter = true;  // the platform's own presenter, else SDL's renderer
    NativeMode native_mode = NativeMode::Auto;  // --presenter layers|render
    // --trust-any-cert / --verify-cert; unset: the settings file decides
    std::optional<bool> trust_any_cert;
    std::string known_hosts;  // --known-hosts FILE; empty: config_dir()/known_hosts
    std::string config;       // --config FILE; empty: config_dir()/urdpc.conf
    // sound: played here (off: the server is asked not to send any), with
    // pictures shown in step with it
    bool audio = true;
    // off: pictures are shown as soon as decoded, the delay of the video
    // alone; on: each waits for its sound (the sound's delay, ~50 ms more)
    bool av_sync = false;
    int audio_latency_ms = 0;   // added to the measured output delay
    int audio_prebuffer_ms = 40;
    int audio_max_ms = 60;           // queued over this: dropped back to the cushion
    int audio_device_frames = 256;   // the output's buffer; 0: the system's default
    // the sound formats offered to the server; it picks among them
    std::vector<AudioCodec> audio_codecs{std::begin(kAllAudioCodecs), std::end(kAllAudioCodecs)};
    bool audio_codecs_given = false;  // --audio-codecs: they, not the quality preset's
    // acknowledge frames once on screen, not once decoded: the server then
    // counts the time pictures wait for their sound as network delay
    bool ack_on_present = false;
    // tell the server how long each frame took here (QoE frame
    // acknowledgements)
    bool qoe = true;
    VideoRange video_range = VideoRange::Auto;  // --video-range
    DecoderChoice decoder = DecoderChoice::Auto;  // --decoder
    std::string dump_h264;                        // --dump-h264
    int decode_threads = -1;                      // --decode-threads (-1: auto)
    bool sw_zero_copy = true;                     // --no-sw-zero-copy
    // share the clipboard with the server; files from it are stored below
    // clip_cache (empty: clip_default_cache_dir())
    bool clipboard = true;
    std::string clip_cache;
    bool trace = false;
    bool stats = false;
    // scripted actions for tests: "SECONDS:ACTION[,...]" with ACTION one of
    // size=WxH, fullscreen, window, snapshot=FILE (a BMP of what was drawn),
    // quit
    std::string script;
};

struct Action
{
    uint64_t at_ms = 0;
    std::string what;
    std::string arg;
};

bool parse_script(const std::string& s, std::vector<Action>* out);
void usage();
// Asks for the password on the terminal without echo; false without a
// terminal (started from the desktop) or on end of input.
bool read_password(const std::string& prompt, std::string* out);
// argv as given to main(); URDPC_PASSWORD from the environment is the
// default password
// The server as the window title shows it: host:port, an IPv6 address in
// brackets ([::1]:3389), the port always (sessions on one host differ by it)
std::string target_label(const Options& o);
bool parse_options(int argc, const char* const* argv, Options* o);

}  // namespace urdpc
