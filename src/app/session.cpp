// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/session.h"

#include "codec/planar.h"
#include "proto/audio_codec.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>
#elif defined(__linux__)
#include <pthread.h>
#endif

namespace urdpc {

void Session::publish(std::function<void(Update&)> fn)
{
    {
        std::lock_guard<std::mutex> lk(mx_);
        fn(pending_);
    }
    wake_();
}

Update Session::take()
{
    std::lock_guard<std::mutex> lk(mx_);
    Update u = std::move(pending_);
    pending_ = {};
    return u;
}

std::string audio_format_label(const AudioFormat& f)
{
    const auto c = audio_codec_of(f);
    const char* name = "?";
    if (c) {
        switch (*c) {
        case AudioCodec::Pcm: name = "PCM"; break;
        case AudioCodec::Alaw: name = "A-law"; break;
        case AudioCodec::Mulaw: name = "mu-law"; break;
        case AudioCodec::ImaAdpcm: name = "IMA ADPCM"; break;
        case AudioCodec::MsAdpcm: name = "MS ADPCM"; break;
        case AudioCodec::Aac: name = "AAC"; break;
        case AudioCodec::Mp3: name = "MP3"; break;
        case AudioCodec::Opus: name = "Opus"; break;
        }
    }
    char khz[32];
    if (f.rate % 1000 == 0)
        std::snprintf(khz, sizeof khz, "%u", f.rate / 1000);
    else
        std::snprintf(khz, sizeof khz, "%.1f", f.rate / 1000.0);
    return std::string(name) + " " + khz + " kHz";
}

SessionStats Session::stats()
{
    std::lock_guard<std::mutex> lk(mx_);
    return stats_;
}

void Session::ended(const std::string& why, bool failed)
{
    if (!why.empty())
        on_log(why);
    publish([=](Update& u) {
        u.ended = true;
        u.failed = failed;
    });
}

void Session::on_log(const std::string& m)
{
    std::fprintf(stderr, "urdpc: %s\n", m.c_str());
}

void Session::unsupported(const std::string& what)
{
    if (warned_.insert(what).second)
        on_log("not supported yet: " + what);
}

void Session::on_active(uint16_t width, uint16_t height)
{
    publish([=](Update& u) { u.desktop = Size{width, height}; });
}

void Session::drain_pool()
{
    if (pool_)
        pool_->wait();  // the lanes' counts not taken yet are lost with them
}

void Session::on_reset_graphics(const GfxResetGraphics& v)
{
    drain_pool();
    flush_ops();
    surfaces_.clear();
    if (v.monitors.size() > 1)
        unsupported("several monitors");
    // after the frames ended before it
    finish_later([this, size = Size{v.width, v.height}] {
        combined_.clear();
        canvases_.clear();  // the bitmap cache stays ([MS-RDPEGFX] 3.3.5.14)
        progressive_.clear();
        publish([&](Update& u) {
            u.desktop = size;
            u.frames.push_back({});  // nothing mapped any more, at once
        });
    });
}

void Session::on_create_surface(const GfxCreateSurface& v)
{
    if (surfaces_.count(v.surface))
        on_delete_surface(v.surface);  // made again without a delete: its lane may still be decoding
    Surface s;
    s.width = v.width;
    s.height = v.height;
    surfaces_[v.surface] = std::move(s);
}

Session::Surface* Session::canvas_surface(uint16_t id)
{
    auto it = surfaces_.find(id);
    if (it == surfaces_.end())
        return nullptr;
    Surface& s = it->second;
    if (!s.canvas) {
        s.canvas = true;
        CanvasOp c;
        c.kind = CanvasOp::Kind::Create;
        c.surface = id;
        c.width = s.width;
        c.height = s.height;
        ops_.push_back(std::move(c));
        if (s.lane) {  // what its video drew so far
            CanvasOp v;
            v.kind = CanvasOp::Kind::Video;
            v.surface = id;
            v.rects.push_back({0, 0, static_cast<uint16_t>(s.width), static_cast<uint16_t>(s.height)});
            ops_.push_back(std::move(v));
        }
    }
    return &s;
}

void Session::flush_ops()
{
    if (ops_.empty())
        return;
    auto ops = std::make_shared<std::vector<CanvasOp>>(std::move(ops_));
    ops_.clear();
    finish_later([this, ops] { run_ops(*ops, nullptr); });
}

void Session::on_delete_surface(uint16_t id)
{
    drain_pool();  // its lane may be decoding
    flush_ops();
    surfaces_.erase(id);
    finish_later([this, id] {
        combined_.erase(id);
        canvases_.erase(id);
        progressive_.drop(id);
    });
    if (id == dump_surface_)
        dump_surface_ = 0;  // the dump goes on with the next surface (a resize makes new ones)
}

void Session::on_map_surface(const GfxMapSurfaceToOutput& v)
{
    auto it = surfaces_.find(v.surface);
    if (it == surfaces_.end())
        return;
    it->second.mapped = true;
    it->second.x = static_cast<int32_t>(v.x);
    it->second.y = static_cast<int32_t>(v.y);
    it->second.target_width = it->second.target_height = 0;
}

void Session::on_map_surface_scaled(const GfxMapSurfaceToScaledOutput& v)
{
    auto it = surfaces_.find(v.surface);
    if (it == surfaces_.end())
        return;
    it->second.mapped = true;
    it->second.x = static_cast<int32_t>(v.x);
    it->second.y = static_cast<int32_t>(v.y);
    it->second.target_width = v.target_width;
    it->second.target_height = v.target_height;
}

bool Session::make_lane(std::unique_ptr<DecodeLane>& lane)
{
    if (lane)
        return true;
    std::string err;
    auto d = make_video_decoder(decoder_choice_, video_range_, &err);
    if (!d) {
        unsupported("H.264 decoding" + (err.empty() ? "" : ": " + err));
        return false;
    }
    if (!pool_) {
        pool_ = std::make_unique<DecodePool>(decode_threads_);
        on_log("decoding threads: " + std::to_string(pool_->threads()));
    }
    on_log("decoder: " + d->name());
    lane = std::make_unique<DecodeLane>(std::move(d));
    return true;
}

void Session::on_wire_to_surface1(const GfxWireToSurface1& v)
{
    io_stats_.bytes += v.bitmap.size();
    if (v.codec != kCodecAvc420 && v.codec != kCodecAvc444 && v.codec != kCodecAvc444v2) {
        if (v.codec != kCodecUncompressed && v.codec != kCodecPlanar && v.codec != kCodecClearCodec) {
            unsupported("codec " + std::to_string(v.codec));
            return;
        }
        if (io_stats_.video.empty())
            io_stats_.video = "bitmaps";
        if (!canvas_surface(v.surface) || v.dest.right <= v.dest.left || v.dest.bottom <= v.dest.top)
            return;
        CanvasOp op;
        op.kind = CanvasOp::Kind::Bitmap;
        op.surface = v.surface;
        op.codec = v.codec;
        op.rect = v.dest;
        op.data.assign(v.bitmap.begin(), v.bitmap.end());
        ops_.push_back(std::move(op));
        return;
    }
    io_stats_.video = v.codec == kCodecAvc420 ? "AVC420" : v.codec == kCodecAvc444 ? "AVC444" : "AVC444v2";
    auto it = surfaces_.find(v.surface);
    if (it == surfaces_.end())
        return;
    Surface& s = it->second;
    // the main view (luma, and chroma averaged: AVC420's picture) and the
    // auxiliary view, either of them may be missing (AVC444's LC)
    std::optional<Avc420> a420;
    std::optional<Avc444> a444;
    const Avc420* luma = nullptr;
    const Avc420* chroma = nullptr;
    if (v.codec == kCodecAvc420) {
        a420 = parse_avc420(v.bitmap);
        luma = a420 ? &*a420 : nullptr;
    } else if ((a444 = parse_avc444(v.bitmap))) {
        if (a444->lc == 0)
            luma = &a444->stream1, chroma = &*a444->stream2;
        else if (a444->lc == 1)
            luma = &a444->stream1;
        else
            chroma = &a444->stream1;
        s.aux_version = v.codec == kCodecAvc444 ? Avc444Version::V1 : Avc444Version::V2;
    }
    if (!luma && !chroma) {
        io_stats_.decode_errors++;
        return;
    }
    if (chroma && !combiner_) {
        std::string err;
        if (!combiner_failed_)
            combiner_ = make_avc444_combiner(&err);
        if (combiner_)
            on_log("AVC444: " + combiner_->name());
        else if (!combiner_failed_)
            unsupported("AVC444: " + err);
        combiner_failed_ = !combiner_;
    }
    if (!make_lane(s.lane))
        return;
    s.changed = true;
    // the whole picture is decoded; the regions only say what changed, and
    // outside them the picture still holds the previous content. Luma
    // without chroma leaves the auxiliary view older than it there: those
    // blocks show the main view's chroma until chroma comes
    if (luma) {
        if (!dump_path_.empty()) {
            if (!dump_) {
                dump_.reset(std::fopen(dump_path_.c_str(), "wb"));
                dump_ids_.reset(std::fopen((dump_path_ + ".ids").c_str(), "w"));
                on_log(dump_ ? "dumping H.264 to " + dump_path_ : "cannot write " + dump_path_);
                if (!dump_)
                    dump_path_.clear();
            }
            if (dump_ && dump_surface_ == 0)
                dump_surface_ = v.surface;
            if (dump_ && v.surface == dump_surface_) {
                std::fwrite(luma->bitstream.data(), 1, luma->bitstream.size(), dump_.get());
                if (dump_ids_)
                    std::fprintf(dump_ids_.get(), "%u\n", dump_frame_id_);
            }
        }
        for (const auto& r : luma->regions)
            s.chroma.set(r.rect.left, r.rect.top, r.rect.right, r.rect.bottom, false);
        // decoded on a pool thread while the next PDU is read
        pool_->submit(*s.lane, luma->bitstream);
    }
    // after the main view: the stream's order (decoded even without a
    // combiner, the main view's next pictures refer to it)
    if (chroma) {
        if (s.chroma.cols == 0)
            s.chroma.resize(s.width, s.height);
        if (combiner_)
            for (const auto& r : chroma->regions)
                s.chroma.set(r.rect.left, r.rect.top, r.rect.right, r.rect.bottom, true);
        pool_->submit(*s.lane, chroma->bitstream, DecodeLane::kAux);
    }
    if (s.canvas) {  // the changed regions into the canvas, once decoded
        CanvasOp op;
        op.kind = CanvasOp::Kind::Video;
        op.surface = v.surface;
        for (const Avc420* view : {luma, chroma})
            if (view)
                for (const auto& r : view->regions)
                    op.rects.push_back(r.rect);
        ops_.push_back(std::move(op));
    }
}

void Session::on_wire_to_surface2(const GfxWireToSurface2& v)
{
    io_stats_.bytes += v.bitmap.size();
    if (io_stats_.video.empty())
        io_stats_.video = "bitmaps";
    Surface* s = canvas_surface(v.surface);
    if (!s)
        return;
    CanvasOp op;
    op.kind = CanvasOp::Kind::Bitmap;
    op.surface = v.surface;
    op.codec = v.codec;
    op.rect = {0, 0, static_cast<uint16_t>(s->width), static_cast<uint16_t>(s->height)};
    op.data.assign(v.bitmap.begin(), v.bitmap.end());
    ops_.push_back(std::move(op));
}

void Session::on_solid_fill(const GfxSolidFill& v)
{
    if (!canvas_surface(v.surface))
        return;
    CanvasOp op;
    op.kind = CanvasOp::Kind::Fill;
    op.surface = v.surface;
    op.color = v.bgra;
    op.rects = v.rects;
    ops_.push_back(std::move(op));
}

void Session::on_surface_to_surface(const GfxSurfaceToSurface& v)
{
    if (!canvas_surface(v.src) || !canvas_surface(v.dst))
        return;
    CanvasOp op;
    op.kind = CanvasOp::Kind::Copy;
    op.surface = v.dst;
    op.src = v.src;
    op.rect = v.rect;
    op.points = v.points;
    ops_.push_back(std::move(op));
}

void Session::on_surface_to_cache(const GfxSurfaceToCache& v)
{
    if (!canvas_surface(v.surface))
        return;
    CanvasOp op;
    op.kind = CanvasOp::Kind::ToCache;
    op.surface = v.surface;
    op.slot = v.slot;
    op.rect = v.rect;
    ops_.push_back(std::move(op));
}

void Session::on_cache_to_surface(const GfxCacheToSurface& v)
{
    if (!canvas_surface(v.surface))
        return;
    CanvasOp op;
    op.kind = CanvasOp::Kind::FromCache;
    op.surface = v.surface;
    op.slot = v.slot;
    op.points = v.points;
    ops_.push_back(std::move(op));
}

void Session::on_evict_cache_entry(uint16_t slot)
{
    CanvasOp op;
    op.kind = CanvasOp::Kind::Evict;
    op.slot = slot;
    ops_.push_back(std::move(op));
}

void Session::fin_warn(const std::string& what)
{
    fin_stats_.decode_errors++;
    if (fin_warned_.insert(what).second)
        on_log(what);
}

namespace {
// w x h at (x, y), as far as 16 bits reach (the publisher clips to the canvas)
GfxRect at(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    auto cap = [](uint32_t v) { return static_cast<uint16_t>(std::min<uint32_t>(v, 0xFFFF)); };
    return {cap(x), cap(y), cap(x + w), cap(y + h)};
}
}  // namespace

void Session::run_ops(std::vector<CanvasOp>& ops, const std::map<uint16_t, DecodedPicture>* pics)
{
    for (CanvasOp& op : ops)
        run_op(op, pics);
}

void Session::run_op(CanvasOp& op, const std::map<uint16_t, DecodedPicture>* pics)
{
    using K = CanvasOp::Kind;
    if (op.kind == K::Create) {
        CanvasState& cs = canvases_[op.surface];
        cs = CanvasState{};
        cs.canvas = Canvas(op.width, op.height);
        progressive_.drop(op.surface);
        return;
    }
    if (op.kind == K::Delete) {
        canvases_.erase(op.surface);
        return;
    }
    if (op.kind == K::Evict) {
        cache_.erase(op.slot);
        return;
    }
    auto it = canvases_.find(op.surface);
    if (it == canvases_.end())
        return;
    CanvasState& cs = it->second;
    Canvas& c = cs.canvas;
    switch (op.kind) {
    case K::Fill:
        for (const GfxRect& r : op.rects) {
            c.fill(r, op.color);
            cs.touch(r);
        }
        break;
    case K::Copy: {
        auto src = canvases_.find(op.src);
        if (src == canvases_.end())
            return;
        for (const auto& [x, y] : op.points) {
            c.copy_from(src == it ? c : src->second.canvas, op.rect, x, y);
            cs.touch(at(x, y, op.rect.right - op.rect.left, op.rect.bottom - op.rect.top));
        }
        break;
    }
    case K::ToCache:
        cache_[op.slot] = c.read(op.rect);
        break;
    case K::FromCache: {
        auto img = cache_.find(op.slot);
        if (img == cache_.end()) {
            fin_warn("graphics: cache slot " + std::to_string(op.slot) + " empty");
            return;
        }
        for (const auto& [x, y] : op.points) {
            c.put(img->second, x, y);
            cs.touch(at(x, y, img->second.width, img->second.height));
        }
        break;
    }
    case K::Video: {
        if (!pics)
            return;
        auto pic = pics->find(op.surface);
        if (pic == pics->end() || !pic->second)
            return;
        std::string err;
        if (!picture_to_canvas(pic->second, op.rects, &c, &err))
            fin_warn("video on a canvas: " + err);
        for (const GfxRect& r : op.rects)
            cs.touch(r);
        break;
    }
    case K::Bitmap: {
        if (op.codec == kCodecProgressive) {  // tiles straight onto the canvas
            std::string err;
            std::vector<GfxRect> drawn;
            if (!progressive_.decode(op.surface, op.data, &c, &err, &drawn))
                fin_warn("graphics: " + err);
            for (const GfxRect& r : drawn)
                cs.touch(r);
            return;
        }
        const uint32_t w = op.rect.right - op.rect.left, h = op.rect.bottom - op.rect.top;
        Image im;
        bool ok = false;
        std::string err;
        if (op.codec == kCodecUncompressed) {
            ok = op.data.size() == static_cast<size_t>(w) * h * 4;
            if (ok) {
                im = Image(w, h);
                im.px.assign(op.data.begin(), op.data.end());
                for (size_t i = 3; i < im.px.size(); i += 4)
                    im.px[i] = 0xFF;  // XRGB: the X byte is not alpha
            }
            err = "uncompressed bitmap of a wrong size";
        } else if (op.codec == kCodecPlanar) {
            ok = decode_planar(op.data, w, h, &im);
            err = "bad planar bitmap";
        } else if (op.codec == kCodecClearCodec) {
            // drawn over the surface's pixels there
            im = Image(w, h);
            const Image under = c.read(op.rect);
            for (uint32_t y = 0; y < under.height; ++y)
                std::memcpy(im.row(y), under.row(y), static_cast<size_t>(under.width) * 4);
            ok = clear_.decode(op.data, &im, &err);
        }
        if (!ok) {
            fin_warn("graphics: " + err);
            return;
        }
        c.put(im, op.rect.left, op.rect.top);
        cs.touch(op.rect);
        break;
    }
    default:
        break;
    }
}

namespace {
int64_t steady_now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

bool Session::on_end_frame(uint32_t frame_id)
{
    const int64_t end_ns = steady_now_ns();
    io_stats_.frames++;
    auto job = std::make_shared<FrameJob>();
    job->combiner = combiner_.get();
    job->items.reserve(surfaces_.size());
    for (auto& [id, s] : surfaces_) {
        if (!s.lane && !s.canvas)
            continue;
        FrameJob::Item it;
        it.canvas = s.canvas;
        it.lane = s.lane != nullptr;
        it.surface = id;
        it.mapped = s.mapped;
        it.width = s.width;
        it.height = s.height;
        it.x = s.x;
        it.y = s.y;
        it.target_width = s.target_width;
        it.target_height = s.target_height;
        it.changed = s.changed;
        it.aux_version = s.aux_version;
        it.chroma_any = combiner_ && s.chroma.any();
        if (it.chroma_any)
            it.chroma = s.chroma;
        if (s.mapped)
            s.changed = false;  // unmapped: changes kept for when it is mapped
        job->items.push_back(std::move(it));
    }
    job->left = static_cast<size_t>(std::count_if(job->items.begin(), job->items.end(),
                                                  [](const FrameJob::Item& it) { return it.lane; }));
    job->ops = std::move(ops_);
    ops_.clear();
    job->io_stats = io_stats_;
    Frame& f = job->frame;
    f.id = ack_on_present_ ? std::optional<uint32_t>(frame_id) : std::nullopt;
    f.ts = frame_ts_;
    frame_ts_.reset();
    f.frame_id = frame_id;
    f.start_ms = frame_start_ms_;
    f.end_ms = clock_ ? clock_() : 0;
    f.start_ns = frame_start_ns_;
    f.end_ns = end_ns;
    // each lane's pictures once the frame's bands are decoded (side by side)
    size_t i = 0;
    for (auto& [id, s] : surfaces_) {
        if (!s.lane && !s.canvas)
            continue;
        if (!s.lane) {
            i++;
            continue;
        }
        pool_->mark(*s.lane, [job, i](DecodeLane& lane) {
            FrameJob::Item& it = job->items[i];
            it.main = lane.picture(DecodeLane::kMain);
            it.aux = lane.picture(DecodeLane::kAux);
            lane.take_counts(&it.errors, &it.decode_us);
            std::lock_guard lk(job->mx);
            if (--job->left == 0)
                job->cv.notify_all();
        });
        i++;
    }
    finish_later([this, job] { finish(*job); });
    // A/B: the I/O thread waits for the frame as before (the sound with it)
    static const bool wait_here = std::getenv("URDPC_AB_FINISH_ON_IO") != nullptr;
    if (wait_here)
        flush();
    return false;  // acknowledged once decoded, by the finishing thread
}

void Session::finish(FrameJob& job)
{
    {
        std::unique_lock lk(job.mx);
        job.cv.wait(lk, [&] { return job.left == 0; });
    }
    Frame& f = job.frame;
    f.decoded_ns = steady_now_ns();
    // the picture each surface shows (video), then the canvases drawn
    std::vector<DecodedPicture> shown(job.items.size());
    std::map<uint16_t, DecodedPicture> canvas_pics;
    for (size_t k = 0; k < job.items.size(); ++k) {
        FrameJob::Item& it = job.items[k];
        fin_stats_.decode_errors += it.errors;
        fin_stats_.decode_us += it.decode_us;
        if ((!it.mapped && !it.canvas) || !it.main)
            continue;
        // the picture it shows: AVC444's views combined, again only when
        // either changed
        DecodedPicture pic = it.main;
        if (!it.aux || !job.combiner || !it.chroma_any) {
            combined_.erase(it.surface);
        } else {
            DecodedPicture& c = combined_[it.surface];
            if (it.changed || !c) {
                const auto t0 = std::chrono::steady_clock::now();
                std::string err;
                // W of the layouts: the views' width aligned to 16
                const uint32_t layout_width = (it.main.width + 15) / 16 * 16;
                c = job.combiner->combine(it.main, it.aux, it.aux_version, layout_width, it.chroma, true, &err);
                fin_stats_.combine_us += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                        .count());
                fin_stats_.combines++;
                if (!c) {
                    fin_stats_.decode_errors++;
                    if (fin_warned_.insert("AVC444 combine: " + err).second)
                        on_log("AVC444 combine: " + err);
                }
            }
            if (c)
                pic = c;
        }
        if (it.canvas)
            canvas_pics[it.surface] = pic;
        else
            shown[k] = pic;
    }
    run_ops(job.ops, &canvas_pics);
    progressive_.end_frame();
    for (size_t k = 0; k < job.items.size(); ++k) {
        FrameJob::Item& it = job.items[k];
        if (!it.mapped)
            continue;
        if (it.canvas) {
            auto c = canvases_.find(it.surface);
            if (c == canvases_.end())
                continue;
            CanvasState& cs = c->second;
            if (cs.dirty || !cs.shown) {
                if (!cs.publisher)
                    cs.publisher = make_canvas_publisher();
                std::string err;
                DecodedPicture p = cs.publisher->publish(cs.canvas.image(), cs.all_damaged ? nullptr : &cs.damage, &err);
                if (p) {
                    cs.shown = std::move(p);
                    cs.dirty = false;
                    cs.all_damaged = false;
                    cs.damage.clear();
                } else {
                    fin_warn("canvas: " + err);
                }
            }
            shown[k] = cs.shown;
        }
        const DecodedPicture& pic = shown[k];
        if (!pic)
            continue;
        Layer l;
        l.picture = pic;
        l.src_width = std::min(it.width, pic.width);
        l.src_height = std::min(it.height, pic.height);
        l.x = it.x;
        l.y = it.y;
        l.width = it.target_width ? it.target_width : it.width;
        l.height = it.target_height ? it.target_height : it.height;
        l.filter = it.target_width || it.target_height ? scaled_filter_ : window_filter_;
        f.layers.push_back(std::move(l));
    }
    SessionStats st = job.io_stats;
    st.decode_errors += fin_stats_.decode_errors;
    st.decode_us = fin_stats_.decode_us;
    st.combine_us = fin_stats_.combine_us;
    st.combines = fin_stats_.combines;
    const uint32_t frame_id = f.frame_id;
    publish([&](Update& u) {
        u.frames.push_back(std::move(f));
        // the UI is not taking them (minimized, busy): keep a bounded
        // number, the older ones are replaced anyway
        // (each frame holds its pictures: 32 waiting made the pools grow to
        // that many; four cover a UI turn that came late)
        constexpr size_t kMaxWaiting = 4;
        while (u.frames.size() > kMaxWaiting) {
            if (u.frames.front().id)
                u.frame_ids.push_back(*u.frames.front().id);
            u.frames.erase(u.frames.begin());
        }
        stats_ = st;
    });
    if (!ack_on_present_ && frame_ack_)
        frame_ack_(frame_id);
}

void Session::finish_later(std::function<void()> fn)
{
    {
        std::lock_guard lk(fin_mx_);
        if (fin_stop_)
            return;
        fin_queue_.push_back(std::move(fn));
        if (!fin_thread_.joinable())
            fin_thread_ = std::thread([this] { finishing(); });
    }
    fin_cv_.notify_one();
}

void Session::finishing()
{
#if defined(__APPLE__)
    // on the way to the screen, as the decoding
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_setname_np("urdpc finish");
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), "urdpc finish");
#endif
    std::unique_lock lk(fin_mx_);
    for (;;) {
        fin_cv_.wait(lk, [this] { return fin_stop_ || !fin_queue_.empty(); });
        if (fin_stop_)
            return;
        std::function<void()> fn = std::move(fin_queue_.front());
        fin_queue_.pop_front();
        fin_busy_ = true;
        lk.unlock();
        fn();
        fn = nullptr;
        lk.lock();
        fin_busy_ = false;
        if (fin_queue_.empty())
            fin_idle_cv_.notify_all();
    }
}

void Session::flush()
{
    std::unique_lock lk(fin_mx_);
    fin_idle_cv_.wait(lk, [this] { return fin_stop_ || (fin_queue_.empty() && !fin_busy_); });
}

void Session::close()
{
    // the marks run (the finishing thread may wait for one), then the
    // finishing thread stops; what it did not get to is dropped
    drain_pool();
    {
        std::lock_guard lk(fin_mx_);
        fin_stop_ = true;
        fin_queue_.clear();
    }
    fin_cv_.notify_all();
    fin_idle_cv_.notify_all();
    if (fin_thread_.joinable())
        fin_thread_.join();
}

Session::~Session()
{
    close();
}

void Session::on_start_frame(const GfxFrameMarker& m)
{
    frame_ts_ = gfx_timestamp_to_day_ms(m.timestamp);
    frame_start_ms_ = clock_ ? clock_() : 0;
    frame_start_ns_ = steady_now_ns();
    dump_frame_id_ = m.frame_id;
}

uint32_t Session::on_sound(const SoundBlock& b)
{
    if (b.wire_format && b.wire_format != sound_format_) {
        sound_format_ = b.wire_format;
        io_stats_.audio = audio_format_label(*b.wire_format);
        std::lock_guard<std::mutex> lk(mx_);
        stats_.audio = io_stats_.audio;  // also without pictures
    }
    return audio_ ? audio_->play(b) : 0;
}

void Session::on_sound_closed()
{
    if (audio_)
        audio_->stream_closed();
}

void Session::on_pointer(const PointerEvent& p)
{
    publish([&](Update& u) {
        if (p.kind == PointerEvent::Kind::Position) {
            u.pointers.push_back(p);
            return;
        }
        // shape changes: only the last one matters, positions stay in order
        std::erase_if(u.pointers, [](const PointerEvent& e) { return e.kind != PointerEvent::Kind::Position; });
        u.pointers.push_back(p);
    });
}

void Session::on_vsync_follow()
{
    publish([](Update& u) { u.vsync_follow = true; });
}

void Session::on_display_control(const DispCaps&)
{
    publish([](Update& u) { u.display_control = true; });
}

void Session::on_clip_ready()
{
    if (clip_)
        clip_->on_ready();
}

void Session::on_clip_remote_formats(const std::vector<ClipKind>& kinds)
{
    if (clip_)
        clip_->on_remote_formats(kinds);
}

void Session::on_clip_data_request(uint64_t serial, ClipKind kind)
{
    if (clip_)
        clip_->on_data_request(serial, kind);
}

void Session::on_clip_data(uint64_t request, std::optional<ClipData> data)
{
    if (clip_)
        clip_->on_data(request, std::move(data));
}

void Session::on_clip_file_contents_request(const FileContentsRequest& r)
{
    if (clip_)
        clip_->on_file_contents_request(r);
}

void Session::on_clip_file_contents(uint32_t stream_id, std::optional<Bytes> data)
{
    if (clip_)
        clip_->on_file_contents(stream_id, std::move(data));
}

}  // namespace urdpc
