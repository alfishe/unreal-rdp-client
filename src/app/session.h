// SPDX-License-Identifier: GPL-3.0-or-later
// The application side of a connection.
//
// Callbacks from RdpClient arrive on the I/O thread. Session keeps the
// graphics surfaces there and hands their video to the decode pool (one lane
// per surface, decoded side by side on worker threads). At the end of each
// frame it marks every lane (DecodePool::mark) and goes on reading; the
// finishing thread waits for the marks, combines AVC444's views and
// publishes the set of pictures to show. The UI thread takes the latest set
// with take() and presents it.
//
// The I/O thread does not wait for the decoding: it reads the sound too, and
// waiting at every End Frame held the sound back for as long as a frame took
// to decode (4K AVC444: 15-65 ms), so it came in bursts and the player cut
// them back to its cushion (urdpc dropped 224 sound blocks in 2.5 min of a
// video, 2026-11-28; heard as stutter).
//
// A frame is acknowledged once decoded, by the finishing thread through
// set_frame_ack() ([MS-RDPEGFX]: the client has decoded it): holding pictures
// back to show them in step with the sound is not the network being slow,
// and the server must not slow down for it. With ack_on_present the UI
// thread acknowledges once on screen instead; frames it did not get to are
// replaced by newer ones (latest wins) and acknowledged with them.
//
// Surfaces a server draws with more than video (Windows: ClearCodec,
// planar, solid fills, copies, the bitmap cache) become canvases: pixels in
// memory, from their first such command on. The I/O thread queues the
// commands in order; the finishing thread runs them once the frame's video
// is decoded (video on a canvas: its regions copied from the decoded
// picture) and publishes each changed canvas as a new picture. Surfaces
// with video alone keep the decoded pictures as they are (no copy).
#pragma once

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "app/audio_player.h"
#include "app/avc444_combiner.h"
#include "app/clip_sync.h"
#include "app/decode_pool.h"
#include "app/picture_pixels.h"
#include "app/resize_policy.h"
#include "app/video_decoder.h"
#include "client/rdp_client.h"
#include "codec/canvas.h"
#include "codec/clear.h"
#include "codec/progressive.h"

namespace urdpc {

// A complete picture: what the surfaces show after a frame.
struct Frame
{
    std::vector<Layer> layers;
    std::optional<uint32_t> id;  // to acknowledge once shown (or replaced); unset: done
    std::optional<uint32_t> ts;  // when the server drew it, ms of its day
    uint32_t frame_id = 0;
    uint64_t start_ms = 0;  // its Start and End Frame taken, of the session's clock
    uint64_t end_ms = 0;
    // steady-clock ns (URDPC_FRAME_LOG): its Start Frame taken, its End
    // Frame taken, its bands decoded
    int64_t start_ns = 0, end_ns = 0, decoded_ns = 0;
};

struct Update
{
    std::vector<Frame> frames;        // oldest first
    std::vector<uint32_t> frame_ids;  // replaced before the UI took them: acknowledge
    std::optional<Size> desktop;      // the desktop size changed
    std::optional<bool> display_control;
    bool vsync_follow = false;  // the server follows the refreshes: ask for shifts
    std::vector<PointerEvent> pointers;
    bool ended = false;
    bool failed = false;
};

struct SessionStats
{
    uint64_t frames = 0;
    uint64_t bytes = 0;
    uint64_t decode_us = 0;
    uint64_t decode_errors = 0;
    uint64_t combine_us = 0;  // AVC444's views made one picture, on the GPU
    uint64_t combines = 0;
    // what the server sends now, for the window title: "AVC420", "AVC444",
    // "AVC444v2" (empty before the first picture); "Opus 48 kHz" etc. (empty
    // without sound)
    std::string video;
    std::string audio;
};

// "Opus 48 kHz", "PCM 44.1 kHz": a sound format for people
std::string audio_format_label(const AudioFormat& f);

class Session : public ClientEvents
{
public:
    // `wake` is called from the I/O thread when take() has something new.
    // clock: for Frame::start_ms and end_ms (ms; null: they stay 0)
    explicit Session(std::function<void()> wake, AudioPlayer* audio = nullptr, bool ack_on_present = false,
                     std::function<uint64_t()> clock = nullptr)
        : wake_(std::move(wake)), audio_(audio), ack_on_present_(ack_on_present), clock_(std::move(clock))
    {
    }
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Acknowledges a decoded frame (unless ack_on_present), from the
    // finishing thread: RdpClient::ack_decoded() through the connection's
    // post(). Before the connection starts.
    void set_frame_ack(std::function<void(uint32_t)> fn) { frame_ack_ = std::move(fn); }
    // Until the frames ended so far are published (and acknowledged).
    void flush();
    // The connection is over: the frames being finished are dropped, none
    // acknowledged any more. After the I/O thread ended.
    void close();

    // UI thread.
    Update take();
    SessionStats stats();
    void ended(const std::string& why, bool failed);

    // ClientEvents, I/O thread.
    void on_log(const std::string& m) override;
    void on_active(uint16_t width, uint16_t height) override;
    void on_reset_graphics(const GfxResetGraphics& v) override;
    void on_create_surface(const GfxCreateSurface& v) override;
    void on_delete_surface(uint16_t id) override;
    void on_map_surface(const GfxMapSurfaceToOutput& v) override;
    void on_map_surface_scaled(const GfxMapSurfaceToScaledOutput& v) override;
    void on_wire_to_surface1(const GfxWireToSurface1& v) override;
    void on_wire_to_surface2(const GfxWireToSurface2& v) override;
    void on_solid_fill(const GfxSolidFill& v) override;
    void on_surface_to_surface(const GfxSurfaceToSurface& v) override;
    void on_surface_to_cache(const GfxSurfaceToCache& v) override;
    void on_cache_to_surface(const GfxCacheToSurface& v) override;
    void on_evict_cache_entry(uint16_t slot) override;
    void on_start_frame(const GfxFrameMarker& m) override;
    bool on_end_frame(uint32_t frame_id) override;
    uint32_t on_sound(const SoundBlock& b) override;
    void on_sound_closed() override;
    void on_pointer(const PointerEvent& p) override;
    void on_display_control(const DispCaps& c) override;
    void on_vsync_follow() override;
    void on_clip_ready() override;
    void on_clip_remote_formats(const std::vector<ClipKind>& kinds) override;
    void on_clip_data_request(uint64_t serial, ClipKind kind) override;
    void on_clip_data(uint64_t request, std::optional<ClipData> data) override;
    void on_clip_file_contents_request(const FileContentsRequest& r) override;
    void on_clip_file_contents(uint32_t stream_id, std::optional<Bytes> data) override;

    // The clipboard's events go there (none: dropped). Before the
    // connection starts; it must outlive the connection.
    void set_clipboard(ClipSync* c) { clip_ = c; }
    // before the first picture
    void set_video_range(VideoRange r) { video_range_ = r; }
    void set_decoder(DecoderChoice c) { decoder_choice_ = c; }
    // decoding threads (0: on the I/O thread; DecodePool::kAuto), before
    // the first picture
    void set_decode_threads(int n) { decode_threads_ = n; }
    // how pictures are enlarged: surfaces the server maps to a target of
    // another size, and the others (the desktop scaled to the window)
    void set_filters(ScaleFilter scaled, ScaleFilter window) { scaled_filter_ = scaled, window_filter_ = window; }
    // --dump-h264: the first surface's H.264 stream goes to `path` (Annex B,
    // as received), then the next one's once it is deleted (a resize), for
    // decoder benchmarks on real streams
    void set_h264_dump(const std::string& path) { dump_path_ = path; }

private:
    struct Surface
    {
        uint32_t width = 0;
        uint32_t height = 0;
        bool mapped = false;
        int32_t x = 0;
        int32_t y = 0;
        uint32_t target_width = 0;  // 0: unscaled
        uint32_t target_height = 0;
        // made with the first video; AVC444: both views, in one stream
        std::unique_ptr<DecodeLane> lane;
        // AVC444: which blocks have chroma as new as their luma; the last
        // combined picture, made again when either view changed
        Avc444Version aux_version = Avc444Version::V2;
        ChromaMask chroma;
        bool changed = false;  // video since the last End Frame
        bool canvas = false;   // drawn by the commands too (CanvasOp)
    };
    // A drawing command on a canvas, run by the finishing thread in order
    struct CanvasOp
    {
        enum class Kind { Create, Delete, Fill, Copy, ToCache, FromCache, Evict, Bitmap, Video };
        Kind kind = Kind::Fill;
        uint16_t surface = 0;  // Copy: the destination
        uint16_t src = 0;      // Copy: the source surface
        uint16_t slot = 0;     // the cache's
        uint16_t codec = 0;    // Bitmap
        uint32_t color = 0;    // Fill: B G R A
        uint32_t width = 0, height = 0;  // Create
        GfxRect rect;                    // Copy, ToCache: the source; Bitmap: where
        std::vector<GfxRect> rects;      // Fill, Video: the regions
        std::vector<std::pair<uint16_t, uint16_t>> points;  // Copy, FromCache: where to
        Bytes data;                                         // Bitmap
    };
    // A frame being finished: what each surface shows, its pictures taken
    // at the lane's mark
    struct FrameJob
    {
        struct Item
        {
            uint16_t surface = 0;
            bool mapped = false;
            uint32_t width = 0, height = 0;
            int32_t x = 0, y = 0;
            uint32_t target_width = 0, target_height = 0;
            bool changed = false;
            bool canvas = false;
            bool lane = false;
            Avc444Version aux_version = Avc444Version::V2;
            bool chroma_any = false;
            ChromaMask chroma;  // when chroma_any (and a combiner)
            // at the mark
            DecodedPicture main, aux;
            uint64_t errors = 0, decode_us = 0;
        };
        std::vector<Item> items;
        std::vector<CanvasOp> ops;  // in the order they came
        Frame frame;
        SessionStats io_stats;
        Avc444Combiner* combiner = nullptr;
        std::mutex mx;
        std::condition_variable cv;
        size_t left = 0;  // marks not run yet
    };
    bool make_lane(std::unique_ptr<DecodeLane>& lane);
    // I/O thread: the surface becomes a canvas (from its video so far);
    // false for an unknown surface
    Surface* canvas_surface(uint16_t id);
    // the commands queued so far run before what is queued next (a
    // surface deleted, graphics reset)
    void flush_ops();
    void unsupported(const std::string& what);
    void publish(std::function<void(Update&)> fn);
    // finishing thread
    void finish(FrameJob& job);
    // pics: each canvas surface's decoded picture at the frame's end (video
    // commands are skipped without)
    void run_ops(std::vector<CanvasOp>& ops, const std::map<uint16_t, DecodedPicture>* pics);
    void run_op(CanvasOp& op, const std::map<uint16_t, DecodedPicture>* pics);
    void fin_warn(const std::string& what);
    void finish_later(std::function<void()> fn);
    void finishing();

    // I/O thread
    std::map<uint16_t, Surface> surfaces_;
    std::vector<CanvasOp> ops_;  // since the last End Frame
    std::set<std::string> warned_;
    SessionStats io_stats_;
    const AudioFormat* sound_format_ = nullptr;  // the last block's, I/O thread
    std::optional<uint32_t> frame_ts_;
    uint64_t frame_start_ms_ = 0;
    int64_t frame_start_ns_ = 0;

    std::mutex mx_;
    Update pending_;
    SessionStats stats_;
    std::function<void()> wake_;
    AudioPlayer* audio_;
    const bool ack_on_present_;
    const std::function<uint64_t()> clock_;
    ClipSync* clip_ = nullptr;
    VideoRange video_range_ = VideoRange::Auto;
    DecoderChoice decoder_choice_ = DecoderChoice::Auto;
    std::string dump_path_;
    std::unique_ptr<FILE, int (*)(FILE*)> dump_{nullptr, &std::fclose};
    uint16_t dump_surface_ = 0;  // 0: the next surface that sends video
    // beside the dump, FILE.ids: the frame id of each access unit written
    // (joins a dumped picture with the frame log)
    std::unique_ptr<FILE, int (*)(FILE*)> dump_ids_{nullptr, &std::fclose};
    uint32_t dump_frame_id_ = 0;
    int decode_threads_ = DecodePool::kAuto;
    ScaleFilter scaled_filter_ = ScaleFilter::Nearest;
    ScaleFilter window_filter_ = ScaleFilter::Linear;
    std::unique_ptr<Avc444Combiner> combiner_;  // made with the first chroma
    bool combiner_failed_ = false;
    // after surfaces_: goes first, its threads stop before the lanes go
    std::unique_ptr<DecodePool> pool_;
    void drain_pool();  // until the lanes are idle

    // the finishing thread: frames in the order they ended; started with
    // the first one
    std::function<void(uint32_t)> frame_ack_;
    std::mutex fin_mx_;
    std::condition_variable fin_cv_, fin_idle_cv_;
    std::deque<std::function<void()>> fin_queue_;
    bool fin_busy_ = false;
    bool fin_stop_ = false;
    std::thread fin_thread_;
    // finishing thread: each surface's last combined picture (AVC444), made
    // again when either view changed; the counts of the lanes and the combines
    std::map<uint16_t, DecodedPicture> combined_;
    SessionStats fin_stats_;
    std::set<std::string> fin_warned_;
    // finishing thread: the canvases, the last picture made of each (made
    // again when drawn on), the bitmap cache (kept across resets) and
    // ClearCodec's and progressive's state (the connection's)
    struct CanvasState
    {
        Canvas canvas;
        bool dirty = true;
        bool all_damaged = true;  // since the last publish: anything, not only `damage`
        std::vector<GfxRect> damage;
        DecodedPicture shown;
        std::unique_ptr<CanvasPublisher> publisher;
        void touch(const GfxRect& r)
        {
            dirty = true;
            if (!all_damaged)
                damage.push_back(r);
        }
    };
    std::map<uint16_t, CanvasState> canvases_;
    std::map<uint16_t, Image> cache_;
    ClearDecoder clear_;
    ProgressiveDecoder progressive_;
};

}  // namespace urdpc
