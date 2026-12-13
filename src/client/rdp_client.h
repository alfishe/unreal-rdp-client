// SPDX-License-Identifier: GPL-3.0-or-later
// The RDP client connection as a state machine without I/O.
//
// The driver feeds received bytes (plaintext, after TLS) into receive() and
// sends whatever take_output() returns. When wants_tls() becomes true the
// driver performs the TLS handshake on the same connection, then calls
// tls_established(). Everything here runs on the driver's thread; other
// threads hand work to the driver.
//
// This separation lets the same code run over TCP + TLS natively and over
// WebSocket in a browser, and lets tests drive it byte by byte.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "proto/buffer.h"
#include "proto/credssp.h"
#include "proto/cliprdr.h"
#include "proto/disp.h"
#include "proto/dvc.h"
#include "proto/fastpath.h"
#include "proto/gfx.h"
#include "proto/mcs.h"
#include "proto/rdp.h"
#include "proto/rdpdr.h"
#include "proto/rdpsnd.h"
#include "proto/zgfx.h"

namespace urdpc {

struct ClientConfig
{
    std::string user;
    std::string password;
    std::string domain;
    // the server's name as the user gave it (NLA: TERMSRV/host)
    std::string host;
    // network level authentication (CredSSP with NTLMv2) when the server
    // wants it and a password is known; off: TLS only (A/B,
    // URDPC_AB_NO_NLA=1)
    bool nla = true;
    // random bytes for NLA (tests); empty: the system's
    RandomFn random;
    std::string client_name = "urdpc";
    uint16_t width = 1920;
    uint16_t height = 1080;
    uint32_t keyboard_layout = 0x409;
    uint32_t desktop_scale = 100;
    uint32_t device_scale = 100;
    bool avc = true;     // offer AVC420 in the graphics pipeline
    bool avc444 = true;  // and AVC444 (graphics pipeline 10 and later)
    bool trace = false;  // log every frame in and out (hex, first 256 bytes)
    // play the server's sound ([MS-RDPEA], channel "rdpsnd"); off: the
    // server is told not to send any (INFO_NOAUDIOPLAYBACK)
    bool audio = false;
    // the sound formats to offer (--audio-codecs), all by default
    std::vector<AudioCodec> audio_codecs{std::begin(kAllAudioCodecs), std::end(kAllAudioCodecs)};
    // share the clipboard ([MS-RDPECLIP], channel "cliprdr")
    bool clipboard = true;
    // tell the server how long each frame took here (RDPGFX QoE frame
    // acknowledgements, graphics pipeline 10 and later); see frame_rendered()
    bool qoe = true;
    // the display refresh to ask the server's monitor for, in Hz (a static
    // channel name, proto/refresh_channel.h); 0: none asked
    uint32_t refresh_hz = 0;
    // the clock for those, in ms (frame_rendered() takes times from it);
    // null: std::chrono::steady_clock
    std::function<uint64_t()> now_ms;
};

struct PointerEvent
{
    enum class Kind { Hidden, Default, Position, Shape };
    Kind kind = Kind::Default;
    uint16_t x = 0;  // position
    uint16_t y = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t hot_x = 0;
    uint16_t hot_y = 0;
    std::vector<uint8_t> bgra;  // premultiplied, top-down
};

// Callbacks from the connection, on the driver's thread.
class ClientEvents
{
public:
    virtual ~ClientEvents() = default;
    virtual void on_log(const std::string&) {}
    virtual void on_active(uint16_t /*width*/, uint16_t /*height*/) {}
    virtual void on_gfx_caps(const GfxCapSet&) {}
    virtual void on_reset_graphics(const GfxResetGraphics&) {}
    virtual void on_create_surface(const GfxCreateSurface&) {}
    virtual void on_delete_surface(uint16_t) {}
    virtual void on_map_surface(const GfxMapSurfaceToOutput&) {}
    virtual void on_map_surface_scaled(const GfxMapSurfaceToScaledOutput&) {}
    virtual void on_start_frame(const GfxFrameMarker&) {}
    virtual void on_wire_to_surface1(const GfxWireToSurface1&) {}
    virtual void on_wire_to_surface2(const GfxWireToSurface2&) {}
    virtual void on_delete_encoding_context(uint16_t /*surface*/, uint32_t /*context*/) {}
    virtual void on_solid_fill(const GfxSolidFill&) {}
    virtual void on_surface_to_surface(const GfxSurfaceToSurface&) {}
    virtual void on_surface_to_cache(const GfxSurfaceToCache&) {}
    virtual void on_cache_to_surface(const GfxCacheToSurface&) {}
    virtual void on_evict_cache_entry(uint16_t) {}
    // Return true to acknowledge right away; otherwise call
    // RdpClient::ack_frame() once the frame is on screen. Not acknowledged
    // automatically while acknowledgements are suspended.
    virtual bool on_end_frame(uint32_t /*frame_id*/) { return true; }
    virtual void on_pointer(const PointerEvent&) {}
    // The server opened the display control channel and sent its limits:
    // from now on request_layout() can change the remote desktop size.
    virtual void on_display_control(const DispCaps&) {}
    // The server follows the display's refreshes (proto/vsync_channel.h).
    virtual void on_vsync_follow() {}
    // Sound to play; returns how long until it has been played (ms), which
    // goes back to the server in the confirmation.
    virtual uint32_t on_sound(const SoundBlock&) { return 0; }
    virtual void on_sound_closed() {}
    // Clipboard (CliprdrClient::Handlers). The channel is up: from now on
    // clip_local_changed() reaches the server.
    virtual void on_clip_ready() {}
    virtual void on_clip_remote_formats(const std::vector<ClipKind>&) {}
    virtual void on_clip_data_request(uint64_t /*serial*/, ClipKind) {}
    virtual void on_clip_data(uint64_t /*request*/, std::optional<ClipData>) {}
    virtual void on_clip_file_contents_request(const FileContentsRequest&) {}
    virtual void on_clip_file_contents(uint32_t /*stream_id*/, std::optional<Bytes>) {}
};

class RdpClient
{
public:
    enum class State {
        Idle,
        WaitConnectionConfirm,
        WaitTls,
        WaitCredssp,
        WaitEarlyAuth,
        WaitConnectResponse,
        WaitAttachUser,
        WaitChannelJoin,
        WaitLicense,
        WaitDemandActive,
        Finalizing,
        Active,
        Closed,
        Failed,
    };

    RdpClient(ClientConfig cfg, ClientEvents* events);

    void start();
    // Plaintext bytes from the server. False after a fatal error.
    bool receive(ByteView data);
    Bytes take_output();
    bool has_output() const { return !out_.empty(); }

    bool wants_tls() const { return state_ == State::WaitTls; }
    // after the handshake: the server certificate's SubjectPublicKey and its
    // SHA-256, which NLA binds to (unused with TLS only)
    void tls_established(ByteView server_public_key = {}, ByteView cert_sha256 = {});

    State state() const { return state_; }
    const std::string& error() const { return error_; }
    uint32_t server_error_info() const { return error_info_; }
    // NLA: the server refused the user name or password (another login may
    // get in)
    bool credentials_refused() const { return credentials_refused_; }

    // Asks the server to send shift_us later (proto/vsync_channel.h);
    // nothing without the channel (a standard server).
    void send_vsync_shift(int32_t shift_us);
    uint64_t vsync_shifts_sent() const { return vsync_shifts_sent_; }
    bool vsync_ready() const { return vsync_ready_; }

    // Application actions.
    void send_input(const std::vector<InputEvent>& events);
    void ack_frame(uint32_t frame_id, uint32_t queue_depth = 0);  // also resumes suspended acks
    // A frame decoded after on_end_frame() returned false: acknowledged as
    // on_end_frame() returning true would have (not while suspended).
    void ack_decoded(uint32_t frame_id);
    void suspend_frame_acks();
    // The frame is on screen (its rendering finished at `when_ms`, of
    // ClientConfig::now_ms): the server gets a QoE frame acknowledgement
    // ([MS-RDPEGFX] 2.2.2.21) with when its Start Frame was taken, Start to
    // End Frame, and End Frame to on screen. Call it after ack_frame() for
    // the frame. Frames replaced before they were shown get none. Nothing is
    // sent if QoE is off, or the server confirmed a version without it.
    void frame_rendered(uint32_t frame_id, uint64_t when_ms);
    bool qoe_active() const;
    uint64_t now_ms() const;
    void refresh(uint16_t width, uint16_t height);
    void set_output(bool enabled);

    // Display control ([MS-RDPEDISP]). True once the server has sent its
    // capabilities on the channel.
    bool can_change_layout() const { return disp_caps_.has_value(); }
    // Asks the server to change the monitor layout; it answers by resetting
    // the graphics (on_reset_graphics) or by a reactivation (on_active).
    // Monitors are normalized first. False if display control is not
    // available, the session is not active or the layout exceeds the server
    // limits; nothing is sent then.
    bool request_layout(std::vector<DispMonitor> monitors);
    // One monitor of the given size, at the configured scale factors.
    bool request_size(uint32_t width, uint32_t height);

    // frames ended and decoded (acknowledged, or decoded while
    // acknowledgements are suspended): an acknowledgement's
    // totalFramesDecoded
    uint64_t frames_decoded() const { return frames_ended_ - decoding_.size(); }

    // Clipboard; no-ops without the channel. See CliprdrClient.
    bool clip_ready() const { return clip_ && clip_->ready(); }
    void clip_local_changed(const std::vector<ClipKind>& kinds);
    void clip_provide(uint64_t serial, const std::optional<ClipData>& data);
    std::optional<uint64_t> clip_request(ClipKind kind);
    void clip_request_file_contents(const FileContentsRequest& r);
    void clip_provide_file_contents(uint32_t stream_id, const std::optional<Bytes>& data);

private:
    bool fail(const std::string& why);
    void log(const std::string& msg);
    void send_x224(ByteView payload);
    void send_mcs(uint16_t channel, ByteView data);
    void send_channel(uint16_t channel, ByteView message);
    void send_share(Bytes pdu) { send_mcs(server_.io_channel, pdu); }
    void send_dvc(uint32_t id, ByteView data);

    bool on_frame(ByteView frame);
    bool on_x224(ByteView frame);
    bool on_mcs(ByteView payload);
    bool on_io_channel(ByteView data);
    bool on_share_data(const ShareData& sd);
    bool on_static_channel(uint16_t channel, ByteView data);
    bool on_fastpath(ByteView frame);
    bool on_slow_pointer(ByteView body);
    void pointer_update(uint8_t code, ByteView data);
    bool on_gfx_message(ByteView msg);
    void on_disp_message(ByteView msg);
    bool on_gfx_pdu(const GfxPdu& pdu);
    void join_next_channel();
    void send_client_info();

    ClientConfig cfg_;
    ClientEvents* ev_;
    State state_ = State::Idle;
    std::string error_;
    uint32_t error_info_ = 0;
    bool credentials_refused_ = false;
    Bytes in_;
    size_t in_off_ = 0;
    Bytes out_;

    uint32_t selected_protocol_ = 0;
    std::unique_ptr<CredSspClient> credssp_;
    bool receive_nla();
    void send_connect_initial();
    ServerSettings server_;
    std::vector<std::string> channel_names_ = {"drdynvc"};
    uint16_t user_id_ = 0;
    std::vector<uint16_t> join_queue_;
    uint32_t share_id_ = 0;
    DemandActive demand_;
    uint32_t vc_chunk_size_ = 1600;
    uint16_t drdynvc_channel_ = 0;
    uint16_t rdpsnd_channel_ = 0;
    uint16_t rdpdr_channel_ = 0;
    std::unique_ptr<RdpdrClient> rdpdr_;
    std::unique_ptr<RdpsndClient> snd_;
    uint16_t cliprdr_channel_ = 0;
    uint16_t vsync_channel_ = 0;
    bool vsync_ready_ = false;  // the server said it serves it
    uint64_t vsync_shifts_sent_ = 0;
    std::unique_ptr<CliprdrClient> clip_;
    void clip_send(std::vector<Bytes>& out);
    std::map<uint16_t, ChannelAssembler> assemblers_;

    std::unique_ptr<DvcClient> dvc_;
    uint32_t gfx_channel_ = 0;
    bool gfx_open_ = false;
    std::unique_ptr<ZgfxDecoder> zgfx_;
    Bytes gfx_buf_;
    bool acks_suspended_ = false;
    uint32_t gfx_version_ = 0;  // confirmed
    struct FrameTimes
    {
        uint32_t id = 0;
        uint64_t start_ms = 0;
        std::optional<uint64_t> end_ms;
    };
    std::deque<FrameTimes> qoe_frames_;  // newest last, bounded
    uint32_t disp_channel_ = 0;
    bool disp_open_ = false;
    std::optional<DispCaps> disp_caps_;
    // End Frames taken, and of them the ones being decoded still: a frame
    // decoded later must not count before (Windows 10 fails its graphics
    // pipeline, error info 0x112F, when totalFramesDecoded runs ahead of
    // the acknowledged frames)
    uint64_t frames_ended_ = 0;
    std::deque<uint32_t> decoding_;  // bounded
    void decoded(uint32_t frame_id);

    FastPathParser fastpath_;
    std::map<uint16_t, PointerEvent> pointer_cache_;
};

const char* to_string(RdpClient::State s);

}  // namespace urdpc
