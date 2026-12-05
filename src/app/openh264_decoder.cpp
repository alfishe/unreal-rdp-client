// SPDX-License-Identifier: GPL-3.0-or-later
// The software H.264 decoder (vendored OpenH264), on every platform: the
// fallback where there is no hardware decoder, and the other side of A/B
// tests (--decoder sw).
//
// Zero copy: a picture is shown from OpenH264's own buffer, held (a local
// change, UrdpcHoldOutput) so the decoder does not reuse it meanwhile. A
// few slots, made once, carry the held pictures; a slot whose picture
// nobody holds any more (use_count 1) lets it go at the next decode call,
// on the decoding thread, as OpenH264 needs. With every slot taken (or
// --no-sw-zero-copy) the picture is copied into a buffer of our own that
// lives as long as it is shown.
//
// System surfaces (sw_surfaces.h; macOS): OpenH264 decodes into IOSurfaces,
// and a picture is a CVPixelBuffer like the hardware decoder's, shown by
// the window server as it is (luma not copied, chroma interleaved once). A
// held picture goes back to the decoder only once nobody else uses its
// surface either (the window server shows it until the next one is on
// screen). The copies then go into NV12 surfaces too.
#include <wels/codec_api.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "app/frame_pool.h"
#include "app/lavc_decoder.h"
#include "app/sw_surfaces.h"
#include "app/video_decoder.h"
#include "codec/h264.h"

namespace WelsDec {
void UrdpcSetCpuFlagMask(uint32_t mask);  // 3rdparty/openh264.cmake: a local change
}
// local changes too (welsDecoderExt.cpp)
void* UrdpcHoldOutput(ISVCDecoder* decoder, const unsigned char* y);
void UrdpcReleaseOutput(void* held);
void UrdpcSetPictureAllocator(ISVCDecoder* decoder,
                              void* (*alloc)(void*, int32_t, int32_t, int32_t, int32_t, size_t, void**),
                              void (*free)(void*, void*), void* user);
void* UrdpcPictureCookie(ISVCDecoder* decoder, const unsigned char* y);

#ifndef URDPC_OPENH264_SIMD
#define URDPC_OPENH264_SIMD "C++ only"
#endif

namespace urdpc {
namespace {

std::atomic<bool> zero_copy_on{true};
std::atomic<bool> surfaces_on{true};

// The decoder itself, shared with the held pictures: it goes away when the
// wrapper and every held picture have (on whichever thread is last; nothing
// decodes then).
struct Core
{
    static constexpr int kSlots = 4;  // URDPC_HELD_PICTURES (decoder.h)
    ISVCDecoder* dec = nullptr;
    void* held[kSlots] = {};  // OpenH264's picture per slot
    sw_surfaces::Allocator* surfaces = nullptr;  // the picture buffers' (outlives the decoder)

    ~Core()
    {
        for (void*& h : held) {
            UrdpcReleaseOutput(h);
            h = nullptr;
        }
        if (dec) {
            dec->Uninitialize();
            WelsDestroyDecoder(dec);
        }
        sw_surfaces::destroy(surfaces);
    }
};

struct Slot : PlanarPicture
{
    std::shared_ptr<Core> core;
    void* surface = nullptr;  // the held picture's (sw_surfaces), or null
};

std::atomic<uint64_t> next_decoder_id{1};
std::atomic<uint64_t> next_serial{1};

class OpenH264Decoder final : public VideoDecoder
{
public:
    OpenH264Decoder(VideoRange range, bool simd, bool zero_copy, bool surfaces)
        : range_(range), simd_(simd), zero_copy_(zero_copy), surfaces_(surfaces && sw_surfaces::available()),
          core_(std::make_shared<Core>())
    {
        if (zero_copy_)
            for (auto& s : slots_) {
                s = std::make_shared<Slot>();
                s->core = core_;
            }
    }

    bool open(std::string* err)
    {
        // the mask is global: decoders are made one at a time
        static std::mutex making;
        std::lock_guard lock(making);
        WelsDec::UrdpcSetCpuFlagMask(simd_ ? 0xFFFFFFFFu : 0u);
        const bool made = WelsCreateDecoder(&core_->dec) == 0 && core_->dec;
        if (!made) {
            core_->dec = nullptr;
            WelsDec::UrdpcSetCpuFlagMask(0xFFFFFFFFu);
            *err = "OpenH264: cannot create the decoder";
            return false;
        }
        SDecodingParam p{};
        p.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        // a damaged picture is not shown; the next IDR frame recovers
        p.eEcActiveIdc = ERROR_CON_DISABLE;
        const long st = core_->dec->Initialize(&p);
        WelsDec::UrdpcSetCpuFlagMask(0xFFFFFFFFu);
        if (st != 0) {
            *err = "OpenH264: cannot initialise the decoder";
            return false;
        }
        int trace = WELS_LOG_QUIET;
        core_->dec->SetOption(DECODER_OPTION_TRACE_LEVEL, &trace);
        if (surfaces_) {
            core_->surfaces = sw_surfaces::make_allocator();
            UrdpcSetPictureAllocator(core_->dec, sw_surfaces::alloc, sw_surfaces::free, core_->surfaces);
        }
        return true;
    }

    std::string name() const override
    {
        return std::string("OpenH264 (software, ") + (simd_ ? URDPC_OPENH264_SIMD : "C++ only") + ")";
    }

    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        *out = {};
        if (annexb.empty())
            return false;
        for (const ByteView unit : split_annexb(annexb)) {
            if ((unit[0] & 0x1F) == kNalSps) {
                tagged_full_ = sps_full_range(unit);
                const auto m = sps_matrix(unit);
                bt601_ = m && (*m == 5 || *m == 6);  // else BT.709, as RDP's AVC is
            }
        }
        const bool full = range_ == VideoRange::Auto ? tagged_full_.value_or(true) : range_ == VideoRange::Full;
        sw_surfaces::set_full_range(core_->surfaces, full);
        release_unheld();
        unsigned char* dst[3] = {};
        SBufferInfo info{};
        const DECODING_STATE st = core_->dec->DecodeFrameNoDelay(annexb.data(), static_cast<int>(annexb.size()), dst, &info);
        if (st != dsErrorFree)
            return false;
        if (info.iBufferStatus != 1 || !dst[0] || !dst[1] || !dst[2])
            return true;  // parameter sets only, or held back
        const SSysMEMBuffer& sb = info.UsrData.sSystemBuffer;
        if (sb.iWidth <= 0 || sb.iHeight <= 0)
            return false;
        const auto w = static_cast<size_t>(sb.iWidth);
        const auto h = static_cast<size_t>(sb.iHeight);
        out->kind = DecodedPicture::Kind::I420;
        out->width = static_cast<uint32_t>(w);
        out->height = static_cast<uint32_t>(h);
        out->surface = id_;
        out->full_range = full;
        out->bt601 = bt601_;
        if (surfaces_)
            return to_surface(dst, sb, out);
        if (const int i = hold(dst); i >= 0) {
            Slot* s = slots_[static_cast<size_t>(i)].get();
            s->plane[0] = dst[0];
            s->plane[1] = dst[1];
            s->plane[2] = dst[2];
            s->stride[0] = sb.iStride[0];
            s->stride[1] = s->stride[2] = sb.iStride[1];
            s->serial = next_serial++;
            out->handle = std::static_pointer_cast<void>(
                std::static_pointer_cast<PlanarPicture>(slots_[static_cast<size_t>(i)]));
            return true;
        }
        const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        std::shared_ptr<Frame> f = pool_->take(w * h + 2 * cw * ch);
        uint8_t* y = f->data.data();
        uint8_t* u = y + w * h;
        uint8_t* v = u + cw * ch;
        copy_plane(y, w, dst[0], sb.iStride[0], w, h);
        copy_plane(u, cw, dst[1], sb.iStride[1], cw, ch);
        copy_plane(v, cw, dst[2], sb.iStride[1], cw, ch);
        f->plane[0] = y;
        f->plane[1] = u;
        f->plane[2] = v;
        f->stride[0] = static_cast<int>(w);
        f->stride[1] = f->stride[2] = static_cast<int>(cw);
        f->serial = next_serial++;
        out->handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(f));
        return true;
    }

private:
    // the picture as a CVPixelBuffer: its own surface, held, or a copy
    bool to_surface(unsigned char* const dst[3], const SSysMEMBuffer& sb, DecodedPicture* out)
    {
        out->kind = DecodedPicture::Kind::CVPixelBuffer;
        out->tags = DecodedPicture::Tags::Clean;  // sw_surfaces tags the matrix (and the siting) alone
        if (const int i = hold(dst); i >= 0) {
            void* surface = UrdpcPictureCookie(core_->dec, dst[0]);
            void* pb = sw_surfaces::finish(surface, dst[1], dst[2], sb.iStride[1], out->width, out->height,
                                           out->full_range, bt601_);
            if (pb) {
                const auto& s = slots_[static_cast<size_t>(i)];
                s->surface = surface;
                s->serial = next_serial++;
                out->surface = sw_surfaces::surface_id(surface);
                out->handle = std::shared_ptr<void>(s, pb);  // the slot holds it
                return true;
            }
            // not a surface of ours, or of the range before: copied instead
            UrdpcReleaseOutput(core_->held[i]);
            core_->held[i] = nullptr;
        }
        const int stride[3] = {sb.iStride[0], sb.iStride[1], sb.iStride[1]};
        uint64_t id = 0;
        void* pb = sw_surfaces::copy(core_->surfaces, dst, stride, out->width, out->height, out->full_range, bt601_, &id);
        if (!pb)
            return false;
        out->surface = id;
        out->handle = std::shared_ptr<void>(pb, sw_surfaces::release);
        return true;
    }

    static void copy_plane(uint8_t* to, size_t to_stride, const uint8_t* from, int from_stride, size_t w, size_t h)
    {
        for (size_t row = 0; row < h; row++)
            std::memcpy(to + row * to_stride, from + row * static_cast<size_t>(from_stride), w);
    }

    // the held pictures nobody shows any more go back to the decoder
    void release_unheld()
    {
        for (size_t i = 0; i < slots_.size(); i++) {
            if (!core_->held[i] || slots_[i].use_count() != 1)
                continue;
            if (slots_[i]->surface && sw_surfaces::in_use(slots_[i]->surface))
                continue;  // on screen still
            slots_[i]->surface = nullptr;
            // the last holder's reads of the planes come before this
            std::atomic_thread_fence(std::memory_order_acquire);
            UrdpcReleaseOutput(core_->held[i]);
            core_->held[i] = nullptr;
        }
    }

    // a free slot, now holding the picture just decoded; -1: none (copy it)
    int hold(unsigned char* const dst[3])
    {
        if (!zero_copy_)
            return -1;
        for (size_t i = 0; i < slots_.size(); i++) {
            if (core_->held[i])
                continue;
            core_->held[i] = UrdpcHoldOutput(core_->dec, dst[0]);
            return core_->held[i] ? static_cast<int>(i) : -1;
        }
        return -1;
    }

    const VideoRange range_;
    const bool simd_;
    const bool zero_copy_;
    const bool surfaces_;
    bool bt601_ = false;  // the stream's matrix
    std::shared_ptr<Core> core_;
    std::array<std::shared_ptr<Slot>, Core::kSlots> slots_;
    std::optional<bool> tagged_full_;  // the stream's video_full_range_flag
    std::shared_ptr<FramePool> pool_ = std::make_shared<FramePool>();
    // the texture cache keys on it: one texture per decoder, reloaded per picture
    const uint64_t id_ = next_decoder_id++ | (uint64_t{1} << 63);
};

}  // namespace

void set_software_zero_copy(bool on)
{
    zero_copy_on = on;
}

bool software_zero_copy()
{
    return zero_copy_on;
}

void set_software_surfaces(bool on)
{
    surfaces_on = on;
}

bool software_surfaces()
{
    return surfaces_on && sw_surfaces::available();
}

std::unique_ptr<VideoDecoder> make_software_decoder(std::string* err, VideoRange range, bool simd)
{
    auto d = std::make_unique<OpenH264Decoder>(range, simd, zero_copy_on.load(), surfaces_on.load());
    if (!d->open(err))
        return nullptr;
    return d;
}

namespace {

// A hardware decoder that, once it hangs (VideoDecoder::hung), hands over to
// the next decoder of the choice (the hung device skipped), which decodes the
// access unit the hang came at; a hang comes at the first picture (an IDR
// one), later ones recover at the next IDR picture.
class Replaceable final : public VideoDecoder
{
public:
    Replaceable(std::unique_ptr<VideoDecoder> d, DecoderChoice choice, VideoRange range)
        : d_(std::move(d)), choice_(choice), range_(range)
    {
    }
    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        if (!d_)
            return false;
        const bool ok = d_->decode(annexb, out);
        if (ok || !d_->hung())
            return ok;
        std::string err;
        auto next = make_video_decoder(choice_, range_, &err);
        std::fprintf(stderr, "urdpc: %s gave up (a hung driver or a lost device); decoding with %s\n",
                     d_->name().c_str(), next ? next->name().c_str() : ("nothing (" + err + ")").c_str());
        d_ = std::move(next);  // the hung one leaves its device as it is
        return d_ && d_->decode(annexb, out);
    }
    std::string name() const override { return d_ ? d_->name() : "none"; }

private:
    std::unique_ptr<VideoDecoder> d_;
    DecoderChoice choice_;
    VideoRange range_;
};

}  // namespace

std::unique_ptr<VideoDecoder> make_video_decoder(DecoderChoice choice, VideoRange range, std::string* err)
{
    if (choice == DecoderChoice::Auto || choice == DecoderChoice::Hardware) {
        std::string hw_err;
        if (auto d = make_platform_decoder(&hw_err, range))
            return std::make_unique<Replaceable>(std::move(d), choice, range);
        if (choice == DecoderChoice::Hardware) {
            *err = hw_err.empty() ? "no hardware decoder here" : hw_err;
            return nullptr;
        }
    }
    if (choice != DecoderChoice::SoftwareC) {
        std::string lavc_err;
        if (auto d = make_lavc_decoder(&lavc_err, range))
            return d;
    }
    return make_software_decoder(err, range, choice != DecoderChoice::SoftwareC);
}

}  // namespace urdpc
