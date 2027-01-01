// SPDX-License-Identifier: GPL-3.0-or-later
// urdpc: the RDP client application.
//
// The UI thread owns the window, the renderer and input; the connection runs
// on its own thread (NativeConnection) and hands frames over through
// Session. Decoded pictures go to the renderer as textures over the
// decoder's memory, and the GPU scales them to the window.
//
// The logic here is the same on every platform. The window, its events and
// the UI thread's run loop are the frontend's (app/frontend.h): AppKit on
// macOS, SDL3 elsewhere (and on macOS for comparison).
//
// Window size changes: when the server offers display control, the desktop
// follows the window (and full screen) once the size settles; until then,
// and on servers without it, the picture is scaled to the window.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "app/audio_player.h"
#include "app/avc444_combiner.h"
#include "app/utf8_env.h"
#include "app/quality.h"
#include "app/av_sync.h"
#include "app/bitrate.h"
#include "app/clip_sync.h"
#include "app/frontend.h"
#include "app/gpu_fallback.h"
#include "app/config.h"
#include "app/known_hosts.h"
#include "app/session_phase.h"
#include "app/session_registry.h"
#include "app/launcher.h"
#include "app/manager.h"
#include "app/login.h"
#include "app/web_dialog.h"
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
#include "app/native_dialog.h"
#endif
#include "app/keymap.h"
#include "app/latency_probe.h"
#include "app/present_pacer.h"
#include "app/precise_waker.h"
#include "present/present_handoff.h"
#include "present/low_latency_pacer.h"
#include "app/options.h"
#include "app/picture_texture.h"
#include "app/presenter.h"
#include "app/cadence.h"
#include "app/jitter_buffer.h"
#include "app/phase_lock.h"
#include "app/resize_policy.h"
#include "app/quit_signals.h"
#include "app/sdl_hints.h"
#include "app/session.h"
#include "app/system_clipboard.h"
#include "client/native_connection.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

using namespace urdpc;

namespace {

uint64_t now_ms()
{
    return static_cast<uint64_t>(SDL_GetTicks());
}

// The native presenters draw system surfaces only: the software decoder's
// I420 pictures (where there are none) need SDL's renderer.
bool software_needs_sdl(const Options& o)
{
    return !software_surfaces() && !native_presenter_shows_memory() &&
           (o.decoder == DecoderChoice::Software || o.decoder == DecoderChoice::SoftwareC);
}

// The platform's own frontend unless URDPC_FRONTEND=sdl (A/B), the presenter
// is SDL's (--presenter sdl) or the pictures need it.
bool use_native_frontend(const Options& o)
{
    if (!native_frontend_built())
        return false;
    if (!sdl_frontend_built())
        return true;  // its presenter only: --presenter sdl and the software decoder fail to start
    if (!o.native_presenter || software_needs_sdl(o))
        return false;
    const char* f = std::getenv("URDPC_FRONTEND");
    return !(f && std::string(f) == "sdl");
}

// The server's certificate changed (app/known_hosts.h): a message box where
// windows can be shown (SDL's: the system's alert, before or without SDL's
// video), else the terminal; no answer is no. (SDL has no box under a windowless video driver.)
bool ask_trust_new_cert(const std::string& question)
{
    if (native_dialogs_available()) {
        const SDL_MessageBoxButtonData buttons[] = {
            {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, "Cancel"},
            {0, 1, "Trust the new certificate"},
        };
        const SDL_MessageBoxData box{SDL_MESSAGEBOX_WARNING, nullptr, "urdpc: the server's certificate changed",
                                     question.c_str(), 2, buttons, nullptr};
        int id = 0;
        if (SDL_ShowMessageBox(&box, &id))
            return id == 1;
        std::fprintf(stderr, "urdpc: no message box: %s\n", SDL_GetError());
    }
#if defined(_WIN32)
    return false;
#else
    if (!isatty(STDIN_FILENO))
        return false;
    std::fprintf(stderr, "%s\nTrust the new certificate? [y/N] ", question.c_str());
    std::fflush(stderr);
    std::string answer;
    if (!std::getline(std::cin, answer))
        return false;
    return answer == "y" || answer == "Y" || answer == "yes" || answer == "Yes";
#endif
}

// ClipSync's side of the connection: RdpClient's clipboard, on the I/O thread
struct RdpClipLink : ClipLink
{
    RdpClient& c;
    explicit RdpClipLink(RdpClient& client) : c(client) {}
    void local_changed(const std::vector<ClipKind>& kinds) override { c.clip_local_changed(kinds); }
    void provide(uint64_t serial, const std::optional<ClipData>& data) override { c.clip_provide(serial, data); }
    std::optional<uint64_t> request(ClipKind kind) override { return c.clip_request(kind); }
    void request_file_contents(const FileContentsRequest& r) override { c.clip_request_file_contents(r); }
    void provide_file_contents(uint32_t stream_id, const std::optional<Bytes>& data) override
    {
        c.clip_provide_file_contents(stream_id, data);
    }
};

class App final : public Frontend::Driver
{
public:
    App(Options o, bool native_frontend) : opt_(std::move(o)), native_frontend_(native_frontend) {}

    // Certificate checks: trust on first use with a known_hosts file, or none
    // at all with "trust any certificate" (command line over urdpc.conf).
    NativeConnection::CertVerifier make_cert_verifier() const
    {
        const std::string dir = config_dir();
        std::vector<std::string> warnings;
        const std::string conf = opt_.config.empty() ? dir + "/urdpc.conf" : opt_.config;
        const Settings s = load_settings(conf, &warnings);
        for (const auto& w : warnings)
            std::fprintf(stderr, "urdpc: %s: %s\n", conf.c_str(), w.c_str());
        const bool trust_any = opt_.trust_any_cert.value_or(s.trust_any_certificate.value_or(false));
        KnownHosts known(opt_.known_hosts.empty() ? dir + "/known_hosts" : opt_.known_hosts);
        return [trust_any, known, host = opt_.host, port = opt_.port,
                change = cert_change_](const std::vector<uint8_t>& sha256, std::string* err) {
            std::string note;
            const bool ok =
                verify_server_cert(trust_any, known, host, port, hex(sha256, ':'), err, &note, change.get());
            if (!note.empty())
                std::fprintf(stderr, "urdpc: %s\n", note.c_str());
            return ok;
        };
    }

    // The session ended: was the user let in, or were the credentials
    // refused (Set Error Info "denied", or NLA's wrong user name or password)?
    bool logged_in() const { return logged_in_; }
    bool denied() const { return denied_; }
    // refused because the server's certificate changed: what changed
    std::optional<CertChange> cert_change() const
    {
        return cert_change_->now.empty() ? std::nullopt : std::optional<CertChange>(*cert_change_);
    }
    // the session ended because the GPU hangs (Presenter::failed), and the
    // window then (for urdpc started again without the GPU)
    bool gpu_hung() const { return gpu_hung_; }
    const GpuFallback& hung_window() const { return hung_window_; }

    // SDL must be initialized (main() does it, with its video for the SDL
    // frontend).
    int run()
    {
        frontend_ = native_frontend_ ? make_native_frontend() : make_sdl_frontend(opt_.native_presenter);
        if (!frontend_) {
            std::fprintf(stderr, "urdpc: no frontend\n");
            return 1;
        }
        std::fprintf(stderr, "urdpc: frontend %s\n", frontend_->name().c_str());
        parse_script(opt_.script, &script_);
        script_start_ = now_ms();
        title_at_ = now_ms() + 1000;
        last_stats_ms_ = now_ms();
        const int w = opt_.width ? opt_.width : 1280;
        const int h = opt_.height ? opt_.height : 720;
        // where it was the last time this connection was up, at that size
        // (a size given wins), if its display is there and it fits; else the
        // default (app/window_place.h). Not with URDPC_AB_DISPLAY (side by
        // side checks: neither used nor kept).
        const char* ab_display = std::getenv("URDPC_AB_DISPLAY");
        if (!ab_display || !*ab_display)
            places_ = std::make_unique<PlaceStore>(config_dir() + "/windows.json");
        place_key_ = target_label(opt_);
        const PlaceRect at =
            place_window(frontend_->displays(), places_ ? places_->get(place_key_) : std::nullopt,
                         frontend_->pointer_position(), w, h, !opt_.width && !opt_.height, frontend_->can_place());
        std::string err;
        if (!frontend_->open("urdpc - " + target_label(opt_), static_cast<int>(std::lround(at.w)),
                             static_cast<int>(std::lround(at.h)), opt_.fullscreen,
                             places_ ? std::optional<PlaceRect>(at) : std::nullopt, &err)) {
            std::fprintf(stderr, "urdpc: %s\n", err.c_str());
            return 1;
        }
        if (!make_presenter())
            return 1;

        // the desktop starts at the window's size in pixels, so it maps 1:1
        const Size start = ResizePolicy::normalize(pixel_size());
        if (opt_.audio && (SDL_WasInit(SDL_INIT_AUDIO) || SDL_InitSubSystem(SDL_INIT_AUDIO))) {
            AudioSettings as;
            // always: without it a burst (after the network or the host
            // stalled) leaves up to max_ms queued for good, the sound that
            // much behind the pictures
            as.drc = true;
            as.extra_latency_ms = opt_.audio_latency_ms;
            as.prebuffer_ms = static_cast<uint32_t>(opt_.audio_prebuffer_ms);
            as.max_ms = static_cast<uint32_t>(std::max(opt_.audio_max_ms, opt_.audio_prebuffer_ms + 10));
            // the threshold follows the sound's arrival spread, up to 150 ms
            // (A/B: max_ms always)
            if (!std::getenv("URDPC_AB_AUDIO_FIXED_MAX"))
                as.max_cap_ms = 150;
            as.drc_target_ms = as.prebuffer_ms;
            audio_ = std::make_unique<AudioPlayer>(as);
        } else if (opt_.audio) {
            std::fprintf(stderr, "urdpc: no sound: %s\n", SDL_GetError());
        }
        ClientConfig& cfg = cfg_;
        cfg.user = opt_.user;
        cfg.password = opt_.password;
        cfg.domain = opt_.domain;
        cfg.host = opt_.host;
        if (const char* ab = std::getenv("URDPC_AB_NO_NLA"); ab && *ab == '1')
            cfg.nla = false;
        cfg.width = static_cast<uint16_t>(start.width);
        cfg.height = static_cast<uint16_t>(start.height);
        const float scale = frontend_->display_scale();
        cfg.desktop_scale = static_cast<uint32_t>(std::lround(std::clamp(scale, 1.0f, 5.0f) * 100));
        cfg.device_scale = 100;
        // AVC444 where its two views can be combined (on the GPU from system
        // surfaces, on the CPU from pictures in memory) and the presenter
        // shows the result
        const bool avc444_here =
            presenter_->shows_rgb() && avc444_combiner_available() &&
            (!avc444_combiner_on_gpu() || opt_.decoder == DecoderChoice::Hardware ||
             opt_.decoder == DecoderChoice::Auto || (opt_.sw_zero_copy && software_surfaces()));
        // the quality preset: what is offered (app/quality.h)
        const QualityOffer offer = quality_offer(opt_, avc444_here);
        cfg.avc444 = offer.avc444;
        cfg.trace = opt_.trace;
        cfg.audio = audio_ != nullptr;
        cfg.audio_codecs = offer.audio_codecs;
        if (opt_.clipboard) {
            clipboard_ = make_system_clipboard();
            if (!clipboard_)
                std::fprintf(stderr, "urdpc: no clipboard sharing on this system yet\n");
        }
        cfg.clipboard = clipboard_ != nullptr;
        cfg.qoe = opt_.qoe;
        // the server's monitor at this display's refresh, unless asked
        cfg.refresh_hz = opt_.refresh ? opt_.refresh : static_cast<uint32_t>(std::lround(refresh_hz()));
        if (cfg.refresh_hz)
            std::fprintf(stderr, "urdpc: asking for a %u Hz monitor\n", cfg.refresh_hz);
        {
            std::string codecs;
            for (const AudioCodec c : offer.audio_codecs)
                codecs += std::string(codecs.empty() ? "" : ",") + audio_codec_name(c);
            std::fprintf(stderr, "urdpc: quality %s: %s, sound %s\n", opt_.quality.c_str(),
                         offer.avc444 ? "AVC444" : "AVC420", codecs.c_str());
        }
        cfg.now_ms = now_ms;
        desktop_ = start;
        policy_.remote_size(start);
        policy_.window_size(pixel_size(), now_ms());
        set_presentation();

        if (!std::getenv("URDPC_AB_NO_PRECISE_WAKE"))  // A/B: hand-overs on the event wait's timeout only
            waker_ = std::make_unique<PreciseWaker>([this] { wake_ui(Wake::Timer); });
        if (clipboard_ && !opt_.clip_cache.empty())
            clip_cache_dir_ = opt_.clip_cache;
        else if (clipboard_)
            clip_cache_dir_ = clip_default_cache_dir();
        if (!clip_cache_dir_.empty())
            clip_cache_cleanup(clip_cache_dir_);  // of earlier runs
        start_connection();

        // SIGTERM, SIGINT, SIGHUP: as the window's close
        quit_signals::set_handler([this] {
            quit_signal_ = true;
            frontend_->wake();
        });
#if !defined(_WIN32) && !defined(__APPLE__)
        // the manager's ask to come to the front (no process may raise another's)
        quit_signals::set_raise_handler([this] {
            raise_asked_ = true;
            frontend_->wake();
        });
        if (!raise_.start(config_dir()))
            std::fprintf(stderr, "urdpc: no file for the manager's raise asks in %s\n", config_dir().c_str());
#endif
        frontend_->run(*this);
#if !defined(_WIN32) && !defined(__APPLE__)
        quit_signals::set_raise_handler(nullptr);
#endif
        quit_signals::set_handler(nullptr);

        end_connection();
        layers_.clear();
        present_thread_.reset();  // no present after the presenter, none of a window going away
        waker_.reset();  // no wakes posted to a window going away
        presenter_.reset();  // the pictures it holds go back before the decoders
        keep_place(true);  // the window's last place, before it goes
        frontend_->close();
        return exit_code_;
    }

    bool running() const override { return running_; }

    // Frontend::Driver: the work of one turn of the UI loop, after its events;
    // returns when to come again
    uint64_t on_turn() override
    {
        if (quit_signal_)
            running_ = false;
#if !defined(_WIN32) && !defined(__APPLE__)
        if (raise_asked_.exchange(false)) {
            const std::string token = raise_.take();
            const char* how = frontend_->raise(token);
            std::fprintf(stderr, "urdpc: to the front at the manager's ask (%s): %s\n",
                         token.empty() ? "no activation token" : "an activation token", how);
        }
#endif
        if (running_)
            turn();
        keep_place(false);
        if (running_ && presenter_ && presenter_->failed()) {
            // nothing would be shown again: said, not a frozen window; main()
            // starts urdpc again without the GPU where it can
            std::fprintf(stderr, "urdpc: the GPU hangs, nothing can be shown through it\n");
            running_ = false;
            exit_code_ = 1;
            gpu_hung_ = true;
            const float density = std::max(frontend_->pixel_density(), 0.5f);
            const Size px = frontend_->pixel_size();
            hung_window_.width = static_cast<int>(std::lround(static_cast<float>(px.width) / density));
            hung_window_.height = static_cast<int>(std::lround(static_cast<float>(px.height) / density));
            hung_window_.fullscreen = frontend_->fullscreen();
        }
        if (running_ && presenter_ && presenter_->device_lost())
            renew_presenter();
        loops_++;
        // the system tells no one of clipboard changes: look often
        uint64_t wake_at = now_ms() + (clip_ ? 250 : 1000);
        if (const auto d = policy_.due())
            wake_at = std::min(wake_at, *d);
        if (!script_.empty())
            wake_at = std::min(wake_at, script_start_ + script_.front().at_ms);
        if (reconnect_at_)
            wake_at = std::min(wake_at, reconnect_at_);
        if (next_frame_at_)
            wake_at = std::min(wake_at, next_frame_at_);
        if (dirty_ && next_present_at_)
            wake_at = std::min(wake_at, next_present_at_);
        if (probe_ && probe_moves_)
            wake_at = std::min(wake_at, probe_move_at_);
        if (const auto d = window_sync_.next_due_ns()) {
            const int64_t ms = (*d - steady_ns()) / 1'000'000 + 1;
            wake_at = std::min(wake_at, now_ms() + static_cast<uint64_t>(std::max<int64_t>(ms, 0)));
        }
        return wake_at;
    }

private:
    Size pixel_size() const { return frontend_->pixel_size(); }

    // A connection with what belongs to it: the session (the surfaces and
    // their decoders), the clipboard's side of it, the I/O thread.
    void start_connection()
    {
        session_ = std::make_unique<Session>([this] { wake_ui(Wake::Session); }, audio_.get(), opt_.ack_on_present, now_ms);
        session_->set_video_range(opt_.video_range);
        session_->set_decoder(opt_.decoder);
        session_->set_decode_threads(opt_.decode_threads);
        session_->set_filters(opt_.scale_filter, opt_.window_filter);
        set_software_zero_copy(opt_.sw_zero_copy);
        session_->set_h264_dump(opt_.dump_h264);
        if (clipboard_) {
            ClipSync::Config cc;
            cc.cache_dir = clip_cache_dir_;
            cc.log = [](const std::string& m) { std::fprintf(stderr, "urdpc: %s\n", m.c_str()); };
            clip_ = std::make_unique<ClipSync>(
                cc,
                [this](std::function<void(ClipLink&)> fn) {
                    conn_->post([fn = std::move(fn)](RdpClient& c) {
                        RdpClipLink link(c);
                        fn(link);
                    });
                },
                [this] { wake_ui(Wake::Other); });
            session_->set_clipboard(clip_.get());
        }
        conn_ = std::make_unique<NativeConnection>(cfg_, session_.get());
        // decoded frames, acknowledged from the session's finishing thread
        session_->set_frame_ack([this](uint32_t id) { conn_->post([id](RdpClient& c) { c.ack_decoded(id); }); });
        conn_->set_cert_verifier(make_cert_verifier());
        io_ = std::thread([this] {
            std::string run_err;
            const bool ok = conn_->run(opt_.host, opt_.port, &run_err);
            const uint32_t info = conn_->client().server_error_info();
            // ERRINFO_SERVER_DENIED_CONNECTION after the login (xrdp,
            // unreal-rdp), or NLA's wrong user name or password (Windows)
            denied_ = info == 0x00000007 || conn_->client().credentials_refused();
            const std::string why = error_info_text(info);
            session_->ended(!ok ? "connection failed: " + run_err : why.empty() ? "disconnected" : "disconnected: " + why,
                            !ok);
        });
    }

    void end_connection()
    {
        if (clip_)
            clip_->close();  // a paste waiting for the server fails now
        conn_->stop();
        io_.join();
        session_->close();  // no more acknowledgements to the connection
        if (clip_) {
            clip_->detach(*clipboard_);  // the server's clipboard cannot be fetched any more
            // a read still in the system clipboard (an owner that does not answer): the
            // reader thread is detached and goes on using it after the ClipSync; it is left
            // alive, the process ends anyway (no poll comes now, so no other read starts)
            if (!clip_->wait_reads(0))
                (void)clipboard_.release();
        }
    }

    // The network lost a session that was up: the window stays, with the last
    // picture, and the session is connected to again (client/reconnect.h).
    // False: it is over.
    bool reconnect_later()
    {
        static const bool off = std::getenv("URDPC_AB_NO_RECONNECT") != nullptr;  // A/B: the window closes
        const bool was_up = up_;
        if (off || denied_ || conn_->client().server_error_info() || !cert_change_->now.empty())
            return false;
        const auto wait = reconnect_.ended(conn_->end(), was_up, now_ms());
        if (!wait)
            return false;
        if (was_up) {
            std::fprintf(stderr, "urdpc: the network lost the connection, connecting again\n");
            report_phase(kPhaseConnecting);
            if (audio_)
                audio_->stream_closed();
        }
        up_ = false;
        reconnect_at_ = std::max<uint64_t>(now_ms() + *wait, 1);
        title_at_ = now_ms();
        return true;
    }

    void reconnect()
    {
        reconnect_at_ = 0;
        end_connection();
        // a new one: the old may still point to the old ClipSync (or was let
        // go with a reader waiting in it, end_connection())
        if (clip_) {
            clipboard_.reset();
            clipboard_ = make_system_clipboard();
        }
        conn_.reset();
        session_.reset();
        clip_.reset();
        // what was about the old connection
        waiting_.clear();
        acks_.clear();
        shown_frames_.clear();
        pressed_.clear();
        buttons_ = 0;
        vsync_follow_ = false;
        phase_ = PhaseLock{};
        jitter_.reset();
        policy_.set_available(false, now_ms());
        last_stats_ = {};
        const Size px = ResizePolicy::normalize(pixel_size());
        if (px.width && px.height) {  // not minimized
            cfg_.width = static_cast<uint16_t>(px.width);
            cfg_.height = static_cast<uint16_t>(px.height);
        }
        start_connection();
    }

    void turn()
    {
        {
            apply(session_->take());
            if (running_ && reconnect_at_ && now_ms() >= reconnect_at_)
                reconnect();
            if (clip_)
                clip_->poll(*clipboard_);
            if (const auto w = schedule())
                next_frame_at_ = now_ms() + static_cast<uint64_t>(std::max(*w, 1));
            else
                next_frame_at_ = 0;
            run_script();
            run_probe();
            if (const auto s = policy_.poll(now_ms())) {
                std::fprintf(stderr, "urdpc: asking for a %ux%u desktop\n", s->width, s->height);
                conn_->post([s = *s](RdpClient& c) { c.request_size(s.width, s.height); });
            }
            take_present_feedback();
            if (dirty_)
                present_when_due();
            window_sync_.run_overdue(steady_ns());  // no picture came for them
            if (now_ms() >= title_at_) {
                const uint64_t now = now_ms();
                title_at_ = now + 1000;
                const SessionStats st = session_->stats();
                const std::string rate = format_bitrate(st.bytes - last_stats_.bytes, now - last_stats_ms_);
                last_stats_ms_ = now;
                // what is sent now: the video mode and the sound format
                std::string codecs;
                for (const std::string* c : {&st.video, &st.audio})
                    if (!c->empty())
                        codecs += " - " + *c;
                char t[384];
                std::snprintf(t, sizeof t, "urdpc - %s - %ux%u%s - %llu fps - %s%s", target_label(opt_).c_str(),
                              desktop_.width, desktop_.height, codecs.c_str(),
                              static_cast<unsigned long long>(st.frames - last_stats_.frames), rate.c_str(),
                              scaled() ? " - scaled" : "");
                if (reconnect_.active())
                    std::snprintf(t, sizeof t, "urdpc - %s - connection lost, connecting again...",
                                  target_label(opt_).c_str());
                const int64_t title_t0 = steady_ns();
                static const bool no_title = std::getenv("URDPC_AB_NO_TITLE") != nullptr;  // A/B: no title updates
                static const bool title_alone = std::getenv("URDPC_AB_TITLE_ALONE") != nullptr;  // A/B: not with a picture
                if (no_title) {
                } else if (title_alone) {
                    frontend_->set_title(t);
                } else {
                    static const bool title_in = std::getenv("URDPC_AB_TITLE_IN_PRESENT") != nullptr;  // A/B
                    window_sync_.post("title", [f = frontend_.get(), s = std::string(t)] { f->set_title(s); },
                                      steady_ns(), FrameSync::kMaxWait,
                                      title_in ? FrameSync::Phase::InTransaction : FrameSync::Phase::AfterPresent);
                }
                if (frame_log_)
                    std::fprintf(frame_log_, "T %lld %lld\n", static_cast<long long>(title_t0),
                                 static_cast<long long>(steady_ns()));
                if (opt_.stats) {
                    const Size px = pixel_size();
                    const uint64_t n = st.frames - last_stats_.frames;
                    std::fprintf(stderr,
                                 "stats fps %llu rate %s decode_ms %.2f combine_ms %.2f errors %llu desktop %ux%u window %ux%u "
                                 "%s present_ms %.1f/%.1f refresh %.2f lead_ms %.0f late %llu drains %llu%s ui loops %llu "
                                 "wakes session %llu presented %llu timer %llu other %llu\n",
                                 static_cast<unsigned long long>(n), rate.c_str(),
                                 n ? static_cast<double>(st.decode_us - last_stats_.decode_us) / 1000.0 / static_cast<double>(n) : 0.0,
                                 st.combines > last_stats_.combines
                                     ? static_cast<double>(st.combine_us - last_stats_.combine_us) / 1000.0 /
                                           static_cast<double>(st.combines - last_stats_.combines)
                                     : 0.0,
                                 static_cast<unsigned long long>(st.decode_errors), desktop_.width, desktop_.height,
                                 px.width, px.height, presenter_->stats_text().c_str(),
                                 presents_ ? present_ms_ / presents_ : 0.0, present_max_ms_, refresh_hz(),
                                 static_cast<double>(ll_pacer_.lead_ns()) / 1e6,
                                 static_cast<unsigned long long>(ll_pacer_.stats().late),
                                 static_cast<unsigned long long>(ll_pacer_.stats().drains),
                                 scaled() ? " scaled" : "", static_cast<unsigned long long>(loops_),
                                 static_cast<unsigned long long>(wakes_[0].exchange(0)),
                                 static_cast<unsigned long long>(wakes_[1].exchange(0)),
                                 static_cast<unsigned long long>(wakes_[2].exchange(0)),
                                 static_cast<unsigned long long>(wakes_[3].exchange(0)));
                    loops_ = 0;
                    presents_ = 0;
                    present_ms_ = present_max_ms_ = 0;
                    {
                        // how even the pictures are: as they come, as handed
                        // to the display, as on the screen (a picture standing
                        // for 200 ms is no jerk)
                        const Cadence::Summary a = cadence_arrive_.take(200'000'000),
                                               h = cadence_shown_.take(200'000'000),
                                               sc = cadence_screen_.take(200'000'000),
                                               ct = cadence_content_.take(200'000'000),
                                               sct = cadence_screen_content_.take(200'000'000);
                        auto ms = [](uint64_t ns) { return static_cast<double>(ns) / 1e6; };
                        if (a.intervals || sc.intervals)
                            std::fprintf(stderr,
                                         "stats cadence arrive p50 %.1f max %.1f gaps %zu bunched %zu | shown p50 %.1f "
                                         "max %.1f gaps %zu bunched %zu | screen p50 %.1f max %.1f gaps %zu bunched %zu | "
                                         "content steps min %.0f p50 %.0f max %.0f ms | on the screen: content steps "
                                         "min %.0f p50 %.0f max %.0f ms, %zu longer, %zu shorter, %zu repeats | "
                                         "jitter buffer %s\n",
                                         ms(a.p50_ns), ms(a.max_ns), a.gaps, a.bunched, ms(h.p50_ns), ms(h.max_ns),
                                         h.gaps, h.bunched, ms(sc.p50_ns), ms(sc.max_ns), sc.gaps, sc.bunched,
                                         ms(ct.min_ns), ms(ct.p50_ns), ms(ct.max_ns), ms(sct.min_ns), ms(sct.p50_ns),
                                         ms(sct.max_ns), sct.gaps, sct.bunched, screen_repeats_, jitter_label().c_str());
                        screen_repeats_ = 0;
                    }
                    // as sent to the server in the QoE acknowledgements
                    const double shown = static_cast<double>(shown_n_);
                    std::fprintf(stderr,
                                 "stats frames shown %llu start_to_end_ms %.1f end_to_screen_avg_ms %.1f "
                                 "end_to_screen_max_ms %llu qoe %s\n",
                                 static_cast<unsigned long long>(shown_n_),
                                 shown_n_ ? static_cast<double>(se_sum_ms_) / shown : 0.0,
                                 shown_n_ ? static_cast<double>(edr_sum_ms_) / shown : 0.0,
                                 static_cast<unsigned long long>(edr_max_ms_), opt_.qoe ? "on" : "off");
                    se_sum_ms_ = edr_sum_ms_ = edr_max_ms_ = shown_n_ = 0;
                    if (audio_) {
                        const AudioStats as = audio_->stats();
                        std::fprintf(stderr,
                                     "stats audio blocks %llu queued_ms %u device_ms %u dropped %llu underruns %llu "
                                     "ratio %.4f av_late_avg_ms %.1f av_late_max_ms %d av_screen_avg_ms %.1f av_screen_max_ms %d spread_ms %u threshold_ms %u gaps %llu "
                                     "crossfades %llu reopens %llu\n",
                                     static_cast<unsigned long long>(as.blocks), as.queued_ms, as.device_ms,
                                     static_cast<unsigned long long>(as.dropped_blocks),
                                     static_cast<unsigned long long>(as.underruns), as.ratio,
                                     av_late_n_ ? static_cast<double>(av_late_sum_) / static_cast<double>(av_late_n_)
                                                : 0.0,
                                     av_late_max_,
                                     av_screen_n_ ? static_cast<double>(av_screen_sum_) / static_cast<double>(av_screen_n_)
                                                  : 0.0,
                                     av_screen_max_, as.spread_ms, as.threshold_ms,
                                     static_cast<unsigned long long>(as.gaps),
                                     static_cast<unsigned long long>(as.crossfades),
                                     static_cast<unsigned long long>(as.reopens));
                        av_late_sum_ = 0;
                        av_late_n_ = 0;
                        av_late_max_ = 0;
                        av_screen_sum_ = 0;
                        av_screen_n_ = 0;
                        av_screen_max_ = 0;
                    }
                }
                last_stats_ = st;
            }
        }
    }

    void run_script()
    {
        while (!script_.empty() && now_ms() >= script_start_ + script_.front().at_ms) {
            const Action a = script_.front();
            script_.erase(script_.begin());
            std::fprintf(stderr, "urdpc: script %s %s\n", a.what.c_str(), a.arg.c_str());
            if (a.what == "size") {
                int w = 0, h = 0;
                if (std::sscanf(a.arg.c_str(), "%dx%d", &w, &h) == 2)
                    frontend_->set_size(w, h);
            } else if (a.what == "fullscreen" || a.what == "window") {
                frontend_->set_fullscreen(a.what == "fullscreen");
            } else if (a.what == "snapshot") {
                snapshot_ = a.arg;
                dirty_ = true;
            } else if (a.what == "quit") {
                running_ = false;
            } else if (a.what == "latency" || a.what == "latency-move") {
                const int n = a.arg.empty() ? 40 : std::atoi(a.arg.c_str());
                probe_.emplace(std::max(2, n));
                probe_moves_ = a.what == "latency-move";
                probe_move_at_ = 0;
                probe_right_ = false;
            }
        }
    }

    bool scaled() const
    {
        const Size px = pixel_size();
        return px != desktop_;
    }

    void set_presentation()
    {
        presenter_->set_desktop(desktop_.width, desktop_.height,
                                opt_.stretch         ? Fit::Stretch
                                : opt_.integer_scale ? Fit::Whole
                                                     : Fit::Letterbox);
        dirty_ = true;
    }

    void apply(Update u)
    {
        if (u.desktop && *u.desktop != desktop_ && u.desktop->width && u.desktop->height) {
            desktop_ = *u.desktop;
            std::fprintf(stderr, "urdpc: desktop %ux%u\n", desktop_.width, desktop_.height);
            policy_.remote_size(desktop_);
            set_presentation();
        }
        if (u.vsync_follow) {
            vsync_follow_ = true;
            std::fprintf(stderr, "urdpc: the server follows the display's refreshes\n");
        }
        if (u.display_control && opt_.remote_resize) {
            std::fprintf(stderr, "urdpc: the server can resize the desktop\n");
            policy_.set_available(true, now_ms());
        }
        for (const auto& p : u.pointers)
            pointer(p);
        if ((!u.frames.empty() || u.desktop) && !up_) {
            up_ = true;
            logged_in_ = true;
            report_phase(kPhaseConnected);
            if (reconnect_.active()) {
                std::fprintf(stderr, "urdpc: connected again\n");
                reconnect_.up();
                title_at_ = now_ms();
                sync_locks();
            }
        }
        for (auto& f : u.frames) {
            if (probe_)
                probe_->decoded(ticks_ms(), f.frame_id, probe_luma(f.layers));
            cadence_arrive_.add(steady_ns());
            if (f.ts)
                jitter_.arrived(*f.ts, steady_ms());
            if (frame_log_)
                std::fprintf(frame_log_, "F %u %u %lld %lld %lld %lld\n", f.frame_id, f.ts ? *f.ts : 0u,
                             static_cast<long long>(f.start_ns), static_cast<long long>(f.end_ns),
                             static_cast<long long>(f.decoded_ns), static_cast<long long>(steady_ns()));
            if (vsync_follow_ && pace()) {
                phase_.arrived(static_cast<double>(steady_ns()) / 1e6, jitter_.delay_ms(steady_ms()).has_value());
                if (const std::optional<int32_t> s = phase_.report(steady_ms())) {
                    phase_shifts_++;
                    phase_last_us_ = *s;
                    conn_->post([s = *s](RdpClient& c) { c.send_vsync_shift(s); });
                }
            }
            waiting_.push_back(std::move(f));
        }
        acks_.insert(acks_.end(), u.frame_ids.begin(), u.frame_ids.end());
        if (u.ended) {
            if (clip_)
                clip_->close();
            if (running_ && reconnect_later())
                return;
            running_ = false;
            exit_code_ = u.failed ? 1 : 0;
        }
    }

    // The pictures that are due: shown now, older ones replaced. Returns ms
    // until the next one is due, if one waits.
    std::optional<int32_t> schedule()
    {
        if (waiting_.empty())
            return std::nullopt;
        std::optional<uint32_t> clock;
        int32_t lead_ms = FrameScheduler::Config{}.lead_ms;
        if (audio_ && opt_.av_sync) {
            clock = audio_->clock(now_ms());
            // timed: the picture whose sound is heard
            // when the refresh it will go to reaches the screen, not the one
            // heard now (that one would show a lead and more after its sound)
            static const bool now_only = std::getenv("URDPC_AB_AV_SYNC_NOW") != nullptr;  // A/B: the sound heard now
            if (clock && !now_only && pace() && presenter_->has_refresh_clock()) {
                const int64_t now_ns = steady_ns();
                std::optional<LowLatencyPacer::Slot> slot = ll_pacer_.slot(now_ns, promised_);
                if (slot && handoff_.taken(slot->refresh_ns))
                    slot = ll_pacer_.slot(now_ns);
                if (slot) {
                    clock = clock_at(clock, now_ns, slot->refresh_ns);
                    lead_ms = std::max<int32_t>(1, static_cast<int32_t>(ll_pacer_.period_ns() / 2'000'000));
                }
            }
        }
        // steady motion: in the server's rhythm (no need when the server
        // times its pictures for the refreshes)
        if (!clock && jitter_on_ && !vsync_follow_)
            clock = jitter_.clock(steady_ms());
        std::vector<std::optional<uint32_t>> ts;
        ts.reserve(waiting_.size());
        for (const auto& f : waiting_)
            ts.push_back(f.ts);
        const FrameScheduler::Decision d = scheduler_.decide(ts, clock, lead_ms);
        for (size_t i = 0; i < d.drop; i++) {
            // the probe's picture replaced by a newer one: that one shows the change
            if (probe_ && waiting_.size() > 1)
                probe_->replaced(waiting_.front().frame_id, waiting_[1].frame_id);
            if (waiting_.front().id)
                acks_.push_back(*waiting_.front().id);
            waiting_.pop_front();
        }
        if (d.show) {
            Frame& f = waiting_.front();
            if (clock && f.ts) {
                const int32_t late = day_diff(*f.ts, *clock);  // > 0: after its sound
                av_late_sum_ += late;
                av_late_n_++;
                av_late_max_ = std::max(av_late_max_, std::abs(late));
            }
            if (probe_)
                probe_->shown(f.frame_id);
            layers_ = std::move(f.layers);
            layers_ts_ = f.ts;
            layers_frame_ = f.frame_id;
            if (f.id)
                acks_.push_back(*f.id);
            shown_frames_.push_back({f.frame_id, f.start_ms, f.end_ms});
            // told the server after the next present: a window hidden for long
            // presents nothing, the newest ones are enough then
            if (shown_frames_.size() > kMaxShownFrames)
                shown_frames_.erase(shown_frames_.begin(),
                                    shown_frames_.end() - static_cast<std::ptrdiff_t>(kMaxShownFrames));
            waiting_.pop_front();  // f is gone
            cadence_shown_.add(steady_ns());
            if (layers_ts_)
                cadence_content_.add(static_cast<uint64_t>(*layers_ts_) * 1'000'000);  // ms of the server's day
            dirty_ = true;
        }
        return d.wait_ms;
    }

    // The display backend: the platform's own unless --presenter sdl, SDL's
    // renderer where there is none or it fails (the SDL frontend).
    bool make_presenter()
    {
        std::string err;
        const bool native = opt_.native_presenter && !software_needs_sdl(opt_);
        if (opt_.native_presenter && !native)
            std::fprintf(stderr, "urdpc: the software decoder's pictures go through SDL's renderer\n");
        NativeMode mode = opt_.native_mode;
#ifdef __APPLE__
        // Core Animation has no such filter: drawn with the GPU
        if (mode == NativeMode::Auto &&
            (opt_.scale_filter == ScaleFilter::Sharp || opt_.window_filter == ScaleFilter::Sharp))
            mode = NativeMode::Render;
#endif
        presenter_ = frontend_->make_presenter(native, mode, opt_.vsync, &err);
        if (!presenter_) {
            std::fprintf(stderr, "urdpc: %s\n", err.c_str());
            return false;
        }
        std::fprintf(stderr, "urdpc: presenter %s\n", presenter_->describe().c_str());
        ll_pacer_.set_queued(presenter_->queues_presents());
        if (const char* m = std::getenv("URDPC_AB_MARGIN_MS"))  // A/B: a fixed margin over a refresh
            ll_pacer_.fix_margin(static_cast<int64_t>(std::atof(m) * 1e6));
        presenter_->set_frame_sync(&window_sync_);
        // presents at their hand-over on a real-time thread: 2 ms of work
        // wanted within 6 ms of the wake
        present_thread_.reset();
        if (presenter_->can_present_off_ui() && presenter_->has_refresh_clock())
            present_thread_ = std::make_unique<PreciseWaker>([this] { present_off_ui(); }, 2'000'000, 6'000'000);
        return true;
    }

    // The GPU's device was lost (Windows reset it, TDR): a new presenter on a
    // new device, the decoders renew themselves (VideoDecoder::hung); the
    // server is asked for the whole desktop again (the pictures held are the
    // lost device's, not drawn). Lost three times within a minute, or no
    // presenter made: the session ends.
    void renew_presenter()
    {
        const uint64_t now = now_ms();
        std::erase_if(losses_, [&](uint64_t t) { return now - t > 60'000; });
        losses_.push_back(now);
        std::fprintf(stderr, "urdpc: the GPU's device was lost (reset by the system): a new presenter\n");
        present_thread_.reset();
        layers_.clear();
        presenter_.reset();
        if (losses_.size() >= 3 || !make_presenter()) {
            std::fprintf(stderr, "urdpc: %s: the session ends\n",
                         losses_.size() >= 3 ? "the device was lost 3 times within a minute" : "no new presenter");
            running_ = false;
            exit_code_ = 1;
            return;
        }
        set_presentation();
        conn_->post([w = desktop_.width, h = desktop_.height](RdpClient& c) {
            c.refresh(static_cast<uint16_t>(w), static_cast<uint16_t>(h));
        });
    }

    // The presenting thread, at a hand-over: the job armed, presented.
    void present_off_ui()
    {
        std::optional<PresentHandoff::Job> j = handoff_.take();
        if (!j)
            return;
        PresentHandoff::Result r;
        r.woke_ns = steady_ns();
        Presenter::PresentMarks m;
        r.ok = presenter_->present_off_ui(j->layers, j->number, j->width, j->height, &m);
        r.number = j->number;
        r.hand_at_ns = j->hand_at_ns;
        r.refresh_ns = j->refresh_ns;
        r.frame = j->frame;
        r.ts = j->ts;
        r.drawable_ns = m.drawable_ns;
        r.scheduled_ns = m.scheduled_ns;
        r.committed_ns = m.committed_ns;
        handoff_.done(std::move(r));
        j.reset();  // the pictures go back now, before the UI thread hears
        wake_ui(Wake::Presented);
    }

    // UI thread: the newest picture to the presenting thread, for `slot`.
    // False: that slot's present was taken meanwhile (the next slot then).
    bool arm_off_ui(const LowLatencyPacer::Slot& slot)
    {
        handoff_.set_period(ll_pacer_.period_ns());
        if (!PresentHandoff::same_slot(off_refresh_ns_, slot.refresh_ns, ll_pacer_.period_ns() / 2)) {
            // the pacer counts the present once per refresh (its hand-over
            // moves a little with each tick), for its hand-over time (the
            // thread hands over then, to some us)
            off_number_ = ll_pacer_.presented(slot, slot.hand_at_ns);
            off_refresh_ns_ = slot.refresh_ns;
        }
        PresentHandoff::Job j;
        j.layers = layers_;
        j.number = off_number_;
        j.hand_at_ns = slot.hand_at_ns;
        j.present_at_ns = slot.present_at_ns;
        j.refresh_ns = slot.refresh_ns;
        j.frame = layers_frame_;
        j.ts = layers_ts_;
        const Size px = pixel_size();
        j.width = static_cast<int>(px.width);
        j.height = static_cast<int>(px.height);
        off_slot_ = slot;
        if (!handoff_.arm(std::move(j)))
            return false;
        present_thread_->arm(slot.hand_at_ns);
        dirty_ = false;
        return true;
    }

    // UI thread: presents the presenting thread did, booked as present()
    // books its own
    void take_off_ui_presents()
    {
        for (const PresentHandoff::Result& r : handoff_.results()) {
            if (!r.ok) {
                dirty_ = true;  // not shown (no drawable): again later
                next_present_at_ = now_ms() + kPresentRetryMs;
                continue;
            }
            presenter_->after_present_off_ui();
            Presenter::PresentMarks m;
            m.drawable_ns = r.drawable_ns;
            m.scheduled_ns = r.scheduled_ns;
            m.committed_ns = r.committed_ns;
            booked(r.number, r.frame, r.ts, r.refresh_ns, r.hand_at_ns, r.woke_ns, r.woke_ns, m, ticks_ms(), false);
        }
    }

    // who woke the UI thread (--stats: wakes a second each)
    enum class Wake { Session, Presented, Timer, Other, Count };
    void wake_ui(Wake w = Wake::Other)
    {
        wakes_[static_cast<int>(w)].fetch_add(1, std::memory_order_relaxed);
        frontend_->wake();
    }

    std::string jitter_label() const
    {
        if (vsync_follow_)
            return "off (the server follows the refreshes: " + std::to_string(phase_shifts_) + " shifts, last " +
                   std::to_string(phase_last_us_ / 1000.0).substr(0, 5) + " ms)";
        if (!jitter_on_)
            return "off";
        const std::optional<int32_t> d = jitter_.delay_ms(steady_ms());
        return d ? std::to_string(*d) + " ms" : "idle";
    }

    // presents go in step with the refreshes (else at once, tearing)
    bool pace() const { return opt_.vsync && opt_.present_pace; }

    // the refresh ticks and screen times the presenter collected
    void take_present_feedback()
    {
        take_off_ui_presents();
        int64_t period = 0;
        for (const int64_t t : presenter_->take_ticks(&period))
            ll_pacer_.refresh(t, period);
        for (const auto& st : presenter_->take_screen_times()) {
            ll_pacer_.shown(st.number, st.on_screen_ns);
            if (frame_log_)
                std::fprintf(frame_log_, "S %llu %lld\n", static_cast<unsigned long long>(st.number),
                             static_cast<long long>(st.on_screen_ns));
            if (st.on_screen_ns)
                cadence_screen_.add(static_cast<uint64_t>(st.on_screen_ns));
            for (auto it = present_ts_.begin(); it != present_ts_.end(); ++it) {
                if (it->first != st.number)
                    continue;
                if (st.on_screen_ns && audio_ && opt_.av_sync) {
                    // the picture against the sound heard when it reached the screen
                    if (const auto c = clock_at(audio_->clock(now_ms()), steady_ns(), st.on_screen_ns)) {
                        const int32_t late = day_diff(it->second, *c);  // > 0: after its sound
                        av_screen_sum_ += late;
                        av_screen_n_++;
                        av_screen_max_ = std::max(av_screen_max_, std::abs(late));
                    }
                }
                if (st.on_screen_ns) {
                    // the content of the pictures that reached the screen
                    if (screen_ts_ && *screen_ts_ == it->second)
                        screen_repeats_++;
                    else
                        cadence_screen_content_.add(static_cast<uint64_t>(it->second) * 1'000'000);
                    screen_ts_ = it->second;
                }
                present_ts_.erase(present_ts_.begin(), it + 1);
                break;
            }
            if (probe_ && st.number == probe_present_ && st.on_screen_ns)
                probe_->on_screen(ticks_ms() - static_cast<double>(steady_ns() - st.on_screen_ns) / 1e6);
        }
    }

    // Presents now if the policy lets it, else sets when to look again.
    void present_when_due()
    {
        next_present_at_ = 0;
        const uint64_t now = now_ms();
        if (!pace()) {
            present();
            return;
        }
        if (!presenter_->visible()) {
            // the system would drop the presents: look again later
            next_present_at_ = now + kHiddenPollMs;
            return;
        }
        if (presenter_->has_refresh_clock()) {
            // the newest picture a lead before the next free refresh, timed
            // for it; no grid (the clock stopped, just started): at once
            presenter_->want_refreshes();
            const int64_t now_ns = steady_ns();
            // a picture waiting for its hand-over keeps the slot it got:
            // a wake a few ms late would move it a refresh on (and the next
            // picture would replace it)
            std::optional<LowLatencyPacer::Slot> slot = ll_pacer_.slot(now_ns, promised_);
            if (slot && handoff_.taken(slot->refresh_ns))
                slot = ll_pacer_.slot(now_ns);  // that one's present went: the next
            // a job armed and not taken yet: the newer picture in its slot
            // (counted already, the pacer offers the next one)
            if (const auto a = present_thread_ ? handoff_.armed_slot() : std::nullopt; a && off_slot_ &&
                                                                                     off_slot_->refresh_ns == a->first)
                slot = off_slot_;
            promised_ = slot;
            // what a refresh shows is the newest picture at its hand-over
            // (a lead before it): due times go midway between those
            if (slot) {
                jitter_.refresh(static_cast<double>(slot->hand_at_ns) / 1e6,
                                static_cast<double>(ll_pacer_.period_ns()) / 1e6);
                phase_.hand_over(static_cast<double>(slot->hand_at_ns) / 1e6,
                                 static_cast<double>(ll_pacer_.period_ns()) / 1e6);
            }
            // off the UI thread unless a window change goes in the transaction
            // or a snapshot is wanted (AppKit, the UI thread's)
            const bool off_ui = present_thread_ && slot && snapshot_.empty() &&
                                !window_sync_.waiting(FrameSync::Phase::InTransaction);
            if (off_ui) {
                if (!arm_off_ui(*slot))
                    next_present_at_ = now;  // taken meanwhile: the next slot at once
                return;
            }
            handoff_.cancel();
            if (!slot || now_ns >= slot->hand_at_ns) {
                present(slot);
            } else {
                next_present_at_ = now + static_cast<uint64_t>((slot->hand_at_ns - now_ns + 999'999) / 1'000'000);
                if (waker_)
                    waker_->arm(slot->hand_at_ns);  // the event wait's ms timeout woke up to 4 ms late
            }
            return;
        }
        const double wait = pacer_.wait_ms(ticks_ms(), refresh_hz());
        if (wait <= 0)
            present();
        else
            next_present_at_ = now + static_cast<uint64_t>(std::ceil(wait));
    }

    // `slot`: the refresh it is for (the low-latency pacer's), none: at once
    void present(const std::optional<LowLatencyPacer::Slot>& slot = std::nullopt)
    {
        const double t0 = ticks_ms();
        dirty_ = false;
        promised_.reset();
        // a present that then fails still takes its refresh: it is rare (no
        // drawable) and costs that refresh only
        const bool counted = presenter_->has_refresh_clock() && pace();
        const int64_t present_start_ns = steady_ns();
        const uint64_t number = counted ? ll_pacer_.presented(slot, steady_ns()) : 0;
        if (!presenter_->present(layers_, number, slot ? slot->present_at_ns : 0, snapshot_)) {
            dirty_ = true;  // not shown (no drawable): again later
            next_present_at_ = now_ms() + kPresentRetryMs;
            return;
        }
        snapshot_.clear();
        booked(number, layers_frame_, layers_ts_, slot ? slot->refresh_ns : 0, slot ? slot->hand_at_ns : 0,
               present_start_ns, waker_ ? waker_->last_wake_ns() : 0, presenter_->last_marks(), t0, counted);
    }

    // a present done (here or by the presenting thread): the frame log, the
    // stats, the acknowledgements
    void booked(uint64_t number, uint32_t frame, std::optional<uint32_t> ts, int64_t refresh_ns, int64_t hand_at_ns,
                int64_t start_ns, int64_t wake_ns, const Presenter::PresentMarks& m, double t0, bool counted)
    {
        if (frame_log_)
            std::fprintf(frame_log_, "P %llu %u %lld %lld %lld %lld %lld %lld %lld %lld\n",
                         static_cast<unsigned long long>(number), frame,
                         static_cast<long long>(m.committed_ns ? m.committed_ns : steady_ns()),
                         static_cast<long long>(refresh_ns), static_cast<long long>(hand_at_ns),
                         static_cast<long long>(start_ns), static_cast<long long>(wake_ns),
                         static_cast<long long>(m.drawable_ns), static_cast<long long>(m.scheduled_ns),
                         static_cast<long long>(m.committed_ns));
        if (number && ts) {
            present_ts_.push_back({number, *ts});
            if (present_ts_.size() > 32)
                present_ts_.pop_front();
        }
        pacer_.presented(t0, pace() && !counted ? refresh_hz() : 0);
        // the time the UI thread spent here, input waiting meanwhile
        const double took = ticks_ms() - t0;
        presents_++;
        present_ms_ += took;
        present_max_ms_ = std::max(present_max_ms_, took);
        if (probe_ && probe_->presented(ticks_ms()))
            probe_present_ = number;
        // on screen now: how long it took, to the stats and the server
        const uint64_t rendered = now_ms();
        for (const auto& s : shown_frames_) {
            if (s.end_ms >= s.start_ms && rendered >= s.end_ms) {
                se_sum_ms_ += s.end_ms - s.start_ms;
                edr_sum_ms_ += rendered - s.end_ms;
                edr_max_ms_ = std::max(edr_max_ms_, rendered - s.end_ms);
                shown_n_++;
            }
        }
        if (!acks_.empty() || !shown_frames_.empty()) {
            // acknowledgements first ([MS-RDPEGFX] 3.3.5.21)
            conn_->post([ids = std::move(acks_), shown = std::move(shown_frames_), rendered](RdpClient& c) {
                for (const uint32_t id : ids)
                    c.ack_frame(id, 0);
                for (const auto& s : shown)
                    c.frame_rendered(s.id, rendered);
            });
            acks_.clear();
            shown_frames_.clear();
        }
    }

    // Keeps the window's place for the next time, once the session is up:
    // half a second after it last moved or was resized, and at the end.
    // Not full screen or minimized (place() has none then).
    void keep_place(bool now)
    {
        if (!places_ || !logged_in_ || (!now && (!place_moved_ms_ || now_ms() - place_moved_ms_ < 500)))
            return;
        place_moved_ms_ = 0;
        const std::optional<SavedPlace> p = frontend_->place();
        if (!p || p->rect.w < kMinPlaceSize || p->rect.h < kMinPlaceSize || p == place_kept_)
            return;
        if (places_->put(place_key_, *p))
            place_kept_ = p;
    }

public:
    // Frontend::Driver
    void on_event(const UiEvent& ev) override
    {
        UiEvent e = ev;
        switch (e.kind) {
        case UiEvent::Kind::DisplayChanged:
            refresh_hz_ = 0;
            break;
        case UiEvent::Kind::Moved:
            place_moved_ms_ = now_ms();
            break;
        case UiEvent::Kind::Quit:
            running_ = false;
            break;
        case UiEvent::Kind::PixelSize:
            place_moved_ms_ = now_ms();
            policy_.window_size(pixel_size(), now_ms());
            dirty_ = true;
            break;
        case UiEvent::Kind::Fullscreen:
            policy_.window_size(pixel_size(), now_ms(), true);
            dirty_ = true;
            break;
        case UiEvent::Kind::Exposed:
            dirty_ = true;
            break;
        case UiEvent::Kind::Minimized:
            conn_->post([](RdpClient& c) { c.set_output(false); });
            break;
        case UiEvent::Kind::Restored:
            conn_->post([](RdpClient& c) { c.set_output(true); });
            break;
        case UiEvent::Kind::FocusLost:
            release_keys();
            break;
        case UiEvent::Kind::FocusGained:
            sync_locks();
            break;
        case UiEvent::Kind::Key:
            jitter_.input(steady_ms());
            key(e);
            break;
        case UiEvent::Kind::Motion:
        case UiEvent::Kind::Button:
        case UiEvent::Kind::Wheel:
            // the pointer is drawn here: moving it needs no picture soon,
            // dragging, clicking and scrolling do
            if (e.kind != UiEvent::Kind::Motion || e.buttons)
                jitter_.input(steady_ms());
            // window coordinates to desktop pixels
            presenter_->window_to_desktop(e.x, e.y, &e.x, &e.y);
            mouse(e);
            break;
        }
    }

private:
    void send(std::vector<InputEvent> ev)
    {
        if (!ev.empty())
            conn_->post([ev = std::move(ev)](RdpClient& c) { c.send_input(ev); });
    }

    void key(const UiEvent& k)
    {
        // Ctrl+Alt+Enter: full screen, not sent
        const bool ctrl_alt = (k.mods & kModCtrl) && (k.mods & kModAlt);
        if (k.scancode == SDL_SCANCODE_RETURN && ctrl_alt) {
            if (k.down && !k.repeat)
                frontend_->set_fullscreen(!frontend_->fullscreen());
            return;
        }
        if (k.down)
            pressed_.insert(k.scancode);
        else if (!pressed_.erase(k.scancode))
            return;  // the press went elsewhere (the hotkey, another window)
        send(key_events(k.scancode, k.down));
    }

    void release_keys()
    {
        std::vector<InputEvent> ev;
        for (const int sc : pressed_) {
            const auto r = key_events(sc, false);
            ev.insert(ev.end(), r.begin(), r.end());
        }
        pressed_.clear();
        if (buttons_) {
            InputEvent m;
            m.kind = InputEvent::Kind::Mouse;
            m.x = mouse_x_;
            m.y = mouse_y_;
            for (const uint16_t b : {kPtrButton1, kPtrButton2, kPtrButton3})
                if (buttons_ & b) {
                    m.pointer_flags = b;
                    ev.push_back(m);
                }
            buttons_ = 0;
        }
        send(std::move(ev));
    }

    void sync_locks()
    {
        const uint32_t m = frontend_->lock_mods();
        InputEvent e;
        e.kind = InputEvent::Kind::Sync;
        e.flags = static_cast<uint8_t>(((m & kModScroll) ? 0x01 : 0) | ((m & kModNum) ? 0x02 : 0) |
                                       ((m & kModCaps) ? 0x04 : 0));
        send({e});
    }

    uint16_t clamp_x(float v) const
    {
        return static_cast<uint16_t>(std::clamp(v, 0.0f, static_cast<float>(desktop_.width - 1)));
    }
    uint16_t clamp_y(float v) const
    {
        return static_cast<uint16_t>(std::clamp(v, 0.0f, static_cast<float>(desktop_.height - 1)));
    }

    static uint16_t wheel_flags(int v)
    {
        // 9-bit two's complement rotation, 120 per notch
        return static_cast<uint16_t>(static_cast<uint16_t>(std::clamp(v, -256, 255)) & 0x1FF);
    }

    void mouse(const UiEvent& e)
    {
        InputEvent m;
        m.kind = InputEvent::Kind::Mouse;
        switch (e.kind) {
        case UiEvent::Kind::Motion:
            mouse_x_ = clamp_x(e.x);
            mouse_y_ = clamp_y(e.y);
            m.pointer_flags = kPtrMove;
            break;
        case UiEvent::Kind::Button: {
            mouse_x_ = clamp_x(e.x);
            mouse_y_ = clamp_y(e.y);
            const bool down = e.down;
            uint16_t b = 0;
            switch (e.button) {
            case kButtonLeft: b = kPtrButton1; break;
            case kButtonRight: b = kPtrButton2; break;
            case kButtonMiddle: b = kPtrButton3; break;
            case kButtonX1:
            case kButtonX2:
                m.kind = InputEvent::Kind::MouseX;
                m.pointer_flags = static_cast<uint16_t>((down ? kPtrXDown : 0) |
                                                        (e.button == kButtonX1 ? kPtrXButton1 : kPtrXButton2));
                break;
            default: return;
            }
            if (b) {
                if (!down && !(buttons_ & b))
                    return;
                buttons_ = static_cast<uint16_t>(down ? buttons_ | b : buttons_ & ~b);
                m.pointer_flags = static_cast<uint16_t>(b | (down ? kPtrDown : 0));
            }
            break;
        }
        case UiEvent::Kind::Wheel: {
            std::vector<InputEvent> ev;
            // trackpads scroll in fractions of a notch: keep the remainder
            wheel_y_ += e.wheel_y * 120;
            wheel_x_ += e.wheel_x * 120;
            for (auto [acc, flag] : {std::pair<float*, uint16_t>{&wheel_y_, kPtrWheel}, {&wheel_x_, kPtrHWheel}}) {
                while (std::fabs(*acc) >= 1) {
                    const int v = static_cast<int>(std::clamp(*acc, -255.0f, 255.0f));
                    *acc -= static_cast<float>(v);
                    InputEvent w = m;
                    w.x = mouse_x_;
                    w.y = mouse_y_;
                    w.pointer_flags = static_cast<uint16_t>(flag | wheel_flags(v));
                    ev.push_back(w);
                }
            }
            send(std::move(ev));
            return;
        }
        default:
            return;
        }
        m.x = mouse_x_;
        m.y = mouse_y_;
        send({m});
    }

    void pointer(const PointerEvent& p)
    {
        switch (p.kind) {
        case PointerEvent::Kind::Hidden:
            frontend_->hide_pointer();
            return;
        case PointerEvent::Kind::Default:
            frontend_->default_pointer();
            return;
        case PointerEvent::Kind::Position: {
            if (!frontend_->focused())
                return;
            float wx = 0, wy = 0;
            presenter_->desktop_to_window(p.x, p.y, &wx, &wy);
            frontend_->warp_pointer(wx, wy);
            return;
        }
        case PointerEvent::Kind::Shape:
            break;
        }
        if (!p.width || !p.height || p.bgra.size() != size_t{p.width} * p.height * 4)
            return;
        // the pointer follows the desktop scale: one desktop pixel is
        // `points` window points
        frontend_->shape_pointer(p, presenter_->desktop_scale() / frontend_->pixel_density());
    }

    Options opt_;
    const bool native_frontend_;
    std::unique_ptr<Frontend> frontend_;
    uint64_t title_at_ = 0;       // the next title and stats update
    uint64_t last_stats_ms_ = 0;  // the last one
    SessionStats last_stats_;
    std::vector<Action> script_;
    uint64_t script_start_ = 0;
    std::string snapshot_;
    // the input to screen round trip (script "latency=N")
    std::optional<LatencyProbe> probe_;

    static double ticks_ms() { return static_cast<double>(SDL_GetTicksNS()) / 1e6; }
    // the jitter buffer's clock (the refresh ticks are on it)
    static uint64_t steady_ms() { return static_cast<uint64_t>(steady_ns() / 1'000'000); }
    static int64_t steady_ns()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    // the brightness at the probe point (the middle, a quarter down) of a frame
    // the refresh rate of the display the window is on, 0 if unknown; cached until a display
    // event (asking AppKit for the window's display on every loop was 1.5% of the client's CPU)
    double refresh_hz() const
    {
        if (refresh_hz_ <= 0)
            refresh_hz_ = frontend_->refresh_hz();
        return refresh_hz_;
    }
    mutable double refresh_hz_ = 0;  // 0: ask again

    PresentPacer pacer_;
    uint64_t next_present_at_ = 0;
    uint32_t presents_ = 0;  // since the last stats line
    double present_ms_ = 0;
    double present_max_ms_ = 0;
    static constexpr uint64_t kProbeMoveMs = 4;  // a 250 Hz mouse
    bool probe_moves_ = false;                    // latency-move: the pointer, not a key
    bool probe_right_ = false;
    bool probe_wiggle_ = false;
    uint64_t probe_move_at_ = 0;

    int probe_luma(const std::vector<Layer>& layers) const
    {
        const int32_t px = static_cast<int32_t>(desktop_.width / 2);
        const int32_t py = static_cast<int32_t>(desktop_.height / 4);
        for (const auto& l : layers) {
            if (px < l.x || py < l.y || int64_t{px} >= int64_t{l.x} + l.width ||
                int64_t{py} >= int64_t{l.y} + l.height || !l.width || !l.height)
                continue;
            const auto sx = static_cast<uint32_t>(static_cast<uint64_t>(px - l.x) * l.src_width / l.width);
            const auto sy = static_cast<uint32_t>(static_cast<uint64_t>(py - l.y) * l.src_height / l.height);
            return picture_luma(l.picture, sx, sy);
        }
        return -1;
    }

    void run_probe()
    {
        if (!probe_)
            return;
        const LatencyProbe::Send what = probe_->poll(ticks_ms());
        if (probe_moves_) {
            // a stream of moves, as a drag gives (every kMoveMs), in the
            // left half; an edge jumps it across the middle
            if (what != LatencyProbe::Send::None)
                probe_right_ = what == LatencyProbe::Send::Press;
            const uint64_t now = now_ms();
            if (what != LatencyProbe::Send::None || now >= probe_move_at_) {
                probe_move_at_ = now + kProbeMoveMs;
                probe_wiggle_ = !probe_wiggle_;
                InputEvent m;
                m.kind = InputEvent::Kind::Mouse;
                m.pointer_flags = kPtrMove;
                m.x = static_cast<uint16_t>(desktop_.width * (probe_right_ ? 3 : 1) / 4 + (probe_wiggle_ ? 8 : 0));
                m.y = static_cast<uint16_t>(desktop_.height / 2 + (probe_wiggle_ ? 4 : 0));
                send({m});
            }
        } else {
            switch (what) {
            case LatencyProbe::Send::Press:
                send(key_events(SDL_SCANCODE_LSHIFT, true));
                break;
            case LatencyProbe::Send::Release:
                send(key_events(SDL_SCANCODE_LSHIFT, false));
                break;
            case LatencyProbe::Send::None:
                break;
            }
        }
        if (probe_->done()) {
            for (const auto& s : probe_->samples())
                std::fprintf(stderr, "urdpc: latency %s decoded %.1f presented %.1f ms\n",
                             s.press ? "press" : "release", s.decoded_ms, s.presented_ms);
            std::fprintf(stderr, "urdpc: %s\n", probe_->summary().c_str());
            if (!probe_moves_)
                send(key_events(SDL_SCANCODE_LSHIFT, false));
            probe_.reset();
        }
    }
    std::unique_ptr<Presenter> presenter_;
    FrameSync window_sync_;  // window changes, with the next present
    std::unique_ptr<PreciseWaker> waker_;  // hand-overs on time
    std::atomic<uint64_t> wakes_[static_cast<int>(Wake::Count)] = {};
    uint64_t loops_ = 0;  // the UI loop's turns since the last stats
    // presents at their hand-over, on a real-time thread (the layers mode)
    PresentHandoff handoff_;
    std::unique_ptr<PreciseWaker> present_thread_;  // after handoff_: stopped first
    uint64_t off_number_ = 0;  // the pacer's number for the slot armed
    int64_t off_refresh_ns_ = 0;  // that slot's refresh
    std::optional<LowLatencyPacer::Slot> off_slot_;  // the slot armed last
    LowLatencyPacer ll_pacer_;  // with a refresh clock: when to present
    uint64_t probe_present_ = 0;  // the present that carried the probe's change
    static constexpr uint64_t kHiddenPollMs = 100;
    static constexpr uint64_t kPresentRetryMs = 5;
    // the clipboard outlives the connection (its tasks point to it)
    std::unique_ptr<LocalClipboard> clipboard_;
    std::unique_ptr<ClipSync> clip_;
    std::unique_ptr<Session> session_;
    std::unique_ptr<NativeConnection> conn_;
    std::thread io_;
    bool running_ = true;
    std::atomic<bool> quit_signal_{false};  // SIGTERM and the like, from their thread
#if !defined(_WIN32) && !defined(__APPLE__)
    RaiseListener raise_;
    std::atomic<bool> raise_asked_{false};  // SIGUSR1, from the signals' thread
#endif
    int exit_code_ = 0;
    bool gpu_hung_ = false;
    GpuFallback hung_window_;
    std::vector<uint64_t> losses_;  // when the GPU's device was lost (ms)
    bool logged_in_ = false;
    bool up_ = false;  // this connection's desktop shows
    ClientConfig cfg_;
    std::string clip_cache_dir_;
    ReconnectPolicy reconnect_;
    uint64_t reconnect_at_ = 0;  // when to connect again (now_ms), 0: not waiting
    std::atomic<bool> denied_{false};
    // written by the certificate check (connection thread), read after run()
    std::shared_ptr<CertChange> cert_change_ = std::make_shared<CertChange>();
    bool dirty_ = false;
    Size desktop_;
    ResizePolicy policy_;
    std::vector<Layer> layers_;
    std::deque<Frame> waiting_;  // complete pictures not shown yet
    // how even the pictures are (stats cadence); the main thread's
    Cadence cadence_arrive_, cadence_shown_, cadence_screen_;
    // the server's capture times of the pictures shown: how far the content
    // moves from one shown picture to the next (even steps: smooth motion)
    Cadence cadence_content_;
    // the same for the pictures on the screen: present number -> capture
    // time (ms of the server's day), the last one on the screen, and how
    // often the same picture came again (a refresh without a new picture)
    std::optional<uint32_t> layers_ts_;
    std::deque<std::pair<uint64_t, uint32_t>> present_ts_;
    std::optional<uint32_t> screen_ts_;
    size_t screen_repeats_ = 0;
    Cadence cadence_screen_content_;
    struct ShownFrame
    {
        uint32_t id;
        uint64_t start_ms;
        uint64_t end_ms;
    };
    std::vector<ShownFrame> shown_frames_;  // since the last present
    static constexpr size_t kMaxShownFrames = 64;
    // per stats period: Start to End Frame, End Frame to on screen
    uint64_t se_sum_ms_ = 0;
    uint64_t edr_sum_ms_ = 0;
    uint64_t edr_max_ms_ = 0;
    uint64_t shown_n_ = 0;
    FrameScheduler scheduler_;
    // $URDPC_AB_JITTER_P95: the delay as first made (p95 over 2 s, at most
    // 25 ms, off for 0.5 s after input), for A/B
    static JitterBuffer::Config jitter_config()
    {
        JitterBuffer::Config c;
        if (std::getenv("URDPC_AB_JITTER_P95")) {
            c.window_ms = 2000;
            c.quantile_pm = 950;
            c.max_ms = 25;
            c.input_quiet_ms = 500;
        }
        return c;
    }
    JitterBuffer jitter_{jitter_config()};
    std::optional<LowLatencyPacer::Slot> promised_;  // the slot of the picture waiting for its hand-over
    PhaseLock phase_;            // what to ask the server for (vsync_follow_)
    bool vsync_follow_ = false;  // the server follows the refreshes
    // debug: every frame's times (F id ts start end decoded ui), present
    // (P number frame hand refresh-asked), screen time (S number ns), steady ns
    FILE* frame_log_ = open_frame_log();
    uint32_t layers_frame_ = 0;
    static FILE* open_frame_log()
    {
        const char* path = std::getenv("URDPC_FRAME_LOG");
        FILE* f = path ? std::fopen(path, "w") : nullptr;
        if (f)
            std::setvbuf(f, nullptr, _IOLBF, 1 << 16);  // whole lines, also when killed
        return f;
    }
    uint64_t phase_shifts_ = 0;
    int32_t phase_last_us_ = 0;
    // $URDPC_NO_JITTER_BUFFER: pictures as they come (A/B)
    const bool jitter_on_ = std::getenv("URDPC_NO_JITTER_BUFFER") == nullptr;
    uint64_t next_frame_at_ = 0;
    // the window's place, kept once connected (app/window_place.h)
    std::unique_ptr<PlaceStore> places_;
    std::string place_key_;
    std::optional<SavedPlace> place_kept_;
    uint64_t place_moved_ms_ = 0;  // moved or resized then, not kept yet
    std::unique_ptr<AudioPlayer> audio_;
    // how far pictures were from their sound when shown (ms, + late)
    int64_t av_late_sum_ = 0;
    uint64_t av_late_n_ = 0;
    int32_t av_late_max_ = 0;
    // the same at the screen time (presenters that report one)
    int64_t av_screen_sum_ = 0;
    uint64_t av_screen_n_ = 0;
    int32_t av_screen_max_ = 0;
    std::vector<uint32_t> acks_;
    std::set<int> pressed_;
    uint16_t buttons_ = 0;
    uint16_t mouse_x_ = 0;
    uint16_t mouse_y_ = 0;
    float wheel_x_ = 0;
    float wheel_y_ = 0;
};

// The connection manager's window over the Manager
class ManagerWindow : public WebApp
{
public:
    explicit ManagerWindow(Manager& m) : m_(m) {}
    void on_message(const std::string& text, std::vector<std::string>* out) override { m_.on_message(text, out); }
    void on_tick(std::vector<std::string>* out) override { m_.tick(out); }

private:
    Manager& m_;
};

// urdpc without a server: the saved connections, each started as its own
// urdpc process
int run_manager()
{
    const std::string program = self_path();
    // drawn as the page (app/native_dialog.h): no web view; Linux: WebKitGTK's
    // page where the drawn windows cannot be (URDPC_NO_NATIVE_DIALOGS)
#if defined(_WIN32) || defined(__APPLE__)
    if (program.empty() || !native_dialogs_available())
        return -1;
#else
    if (program.empty() || (!native_dialogs_available() && !web_dialogs_available()))
        return -1;
#endif
    const std::string dir = config_dir();
#if defined(_WIN32)
    // started from Explorer: the console Windows opened for urdpc.exe (a
    // console program) is ours alone; the manager is a window, the console goes
    DWORD procs[2];
    if (GetConsoleProcessList(procs, 2) == 1)
        FreeConsole();
#endif
    // one manager: another running comes to the front instead
    ManagerLock lock;
    if (int64_t other = 0; !lock.take(dir + "/manager.lock", &other)) {
        if (other)
            activate_process(other);
        return 0;
    }
#if defined(_WIN32)
    WinLauncher launcher(program);
#else
    PosixLauncher launcher(program);
#endif
    launcher.on_focus = [](int64_t pid) { activate_process(pid); };
    Manager m({dir + "/profiles.json", dir + "/logins", dir + "/logs", dir + "/sessions"}, launcher);
    ManagerWindow w(m);
#if defined(_WIN32) || defined(__APPLE__)
    return run_native_manager("Remote desktops", w) ? 0 : -1;
#else
    if (native_dialogs_available())
        return run_native_manager("Remote desktops", w) ? 0 : -1;
    if (!run_web_window({"Remote desktops", manager_page(), 620, 560}, w, 360, 300))
        return -1;
    return 0;
#endif
}

}  // namespace

int main(int argc, char** argv)
{
    use_utf8_file_names();  // argv: SDL's, UTF-8 from the UTF-16 command line
    if (argc == 1) {
        const int code = run_manager();
        if (code >= 0)
            return code;
        // no window here: the command line
    }
    // before any thread (SDL's included)
    quit_signals::start();
    Options o;
    if (!parse_options(argc, argv, &o)) {
        usage();
        return 2;
    }
    // started again after the GPU hung (app/gpu_fallback.h): nothing on the
    // GPU, the login and the window handed over
    const bool without_gpu = gpu_fallback_active();
    if (without_gpu) {
        std::fprintf(stderr, "urdpc: started again without the GPU (it hung): decoding on the CPU, drawing with "
                             "SDL's software renderer\n");
        o.decoder = DecoderChoice::Software;
        o.native_presenter = false;
        if (auto f = gpu_fallback_take()) {
            o.user = f->user;
            o.password = f->password;
            if (f->width > 0 && f->height > 0) {
                o.width = f->width;
                o.height = f->height;
            }
            o.fullscreen = f->fullscreen;
        }
    }
    for (const auto& [name, value] : sdl_hints())
        SDL_SetHint(name, value);
    if (without_gpu)
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    // the output's buffer: SDL's default on macOS is 1024 frames, two of
    // which (~43 ms at 48 kHz) are always ahead of what is heard
    if (o.audio_device_frames > 0)
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, std::to_string(o.audio_device_frames).c_str());
    const bool native = use_native_frontend(o);
    // SDL without its video under the native frontend: the sound and the clock
    if (!SDL_Init(native ? 0 : SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "urdpc: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    // in the session registry while it runs: a manager started later shows
    // it (app/session_registry.h); its phase to a file of its own when no
    // manager gave one
#if defined(_WIN32)
    const int64_t pid = GetCurrentProcessId();
#else
    const int64_t pid = ::getpid();
#endif
    const std::string registry = config_dir() + "/sessions";
    struct OwnPhase
    {
        std::string path;
        ~OwnPhase()
        {
            if (!path.empty())
                std::remove(path.c_str());
        }
    } own_phase;
    if (!env_utf8(kPhaseFileEnv)) {
        own_phase.path = registry + "/" + std::to_string(pid) + ".phase";
#if defined(_WIN32)
        _wputenv_s(widen(kPhaseFileEnv).c_str(), widen(own_phase.path).c_str());
#else
        ::setenv(kPhaseFileEnv, own_phase.path.c_str(), 1);
#endif
    }
    SessionRecord record;
    if (!record.open(registry, {pid, o.host, o.port, o.user, env_utf8(kPhaseFileEnv).value_or("")}))
        std::fprintf(stderr, "urdpc: not in the session registry %s (a manager will not show this session)\n",
                     registry.c_str());

    const CredentialStore store(config_dir() + "/logins");
    LoginContext lc;
    lc.host = o.host;
    lc.port = o.port;
    lc.user = o.user;
    lc.password = o.password;
    lc.store = &store;
#if defined(_WIN32) || defined(__APPLE__)
    if (native_dialogs_available())
        lc.form = run_native_login;  // drawn as the page: no web view
#else
    if (native_dialogs_available())
        lc.form = run_native_login;
    else if (web_dialogs_available())
        lc.form = [](const FlatJson& init) -> std::optional<FlatJson> {
            const auto answer = run_web_dialog({"urdpc", login_page(init), 420, 280});
            return answer ? parse_flat_json(*answer) : std::nullopt;
        };
#endif
    lc.terminal = read_password;
    // a login window over a session without one: it came up in the middle of
    // a test, and after it AppKit's events were left to nobody
    lc.unattended = !native && windowless_video_driver(SDL_GetCurrentVideoDriver());

    int code = 0;
    std::string error;
    std::optional<LoginChoice> last;
    for (bool retry = false;; retry = true) {
        report_phase(kPhaseLogin);
        const auto login = choose_login(lc, error, last ? &*last : nullptr);
        if (!login) {
            code = retry ? 1 : 0;
            break;
        }
        last = login;
        Options run = o;
        run.user = login->user;
        run.password = login->password;
        report_phase(kPhaseConnecting);
        auto app_ptr = std::make_unique<App>(run, native);
        code = app_ptr->run();
        // the server's certificate changed: the user decides; trusted, the
        // same login connects again
        if (const auto change = app_ptr->cert_change()) {
            const KnownHosts known(o.known_hosts.empty() ? config_dir() + "/known_hosts" : o.known_hosts);
            std::string note;
            report_phase(kPhaseCertificate);
            const bool trusted = trust_changed_cert(known, o.host, o.port, *change, ask_trust_new_cert, &note);
            std::fprintf(stderr, "urdpc: %s\n", note.c_str());
            if (trusted) {
                report_phase(kPhaseConnecting);
                app_ptr = std::make_unique<App>(run, native);
                code = app_ptr->run();
            }
        }
        App& app = *app_ptr;
        if (app.gpu_hung()) {
            // what is left of the GPU's work is not freed: the driver's
            // teardown at exit would wait for it for good (NVIDIA) or abort.
            // Once: urdpc again without the GPU (returns only if it cannot)
            if (!without_gpu) {
                GpuFallback f = app.hung_window();
                f.user = login->user;
                f.password = login->password;
                std::fprintf(stderr, "urdpc: starting again without the GPU\n");
                (void)gpu_fallback_restart(argv, f);
            }
            std::fprintf(stderr, "urdpc: the session ends (--presenter sdl draws with SDL's renderer)\n");
            std::fflush(nullptr);
            std::_Exit(code);
        }
        after_login(lc, *login, app.logged_in(), app.denied());
        if (!app.denied() || quit_signals::received())
            break;
        error = "The server refused the user name or password.";
        std::fprintf(stderr, "urdpc: %s\n", error.c_str());
        // without the form: on after a refused given or remembered password
        // (to the remembered one, or the terminal), not after a typed one
        if (!lc.form && login->source != LoginSource::Stored && login->source != LoginSource::Given)
            break;
    }
    SDL_Quit();
    return code;
}
