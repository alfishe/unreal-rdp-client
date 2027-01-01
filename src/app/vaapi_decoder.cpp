// SPDX-License-Identifier: GPL-3.0-or-later
// The hardware decoder of Linux's VA-API (Intel's and AMD's GPUs; NVIDIA's
// has NVDEC, nvdec_decoder.cpp).
//
// libva is loaded when the first decoder is made (libva.so.2,
// libva-drm.so.2), nothing is linked: urdpc runs where there is none.
// Each decoder opens its own render node (/dev/dri/renderD*, the first
// that decodes H.264; URDPC_VA_DEVICE names one), so decoders on different
// threads share nothing.
//
// VA-API decodes slices, it does not parse the stream: the parameter sets
// and slice headers are parsed here (codec/h264_syntax.h), and the
// reference pictures, their lists and the output order are kept here
// (codec/h264_dpb.h). A decoded picture is copied out of its surface:
// - while the Vulkan presenter lives on the same GPU (its render node):
//   by the GPU into a picture of its device (Kind::Vulkan,
//   vulkan_pictures.h), the surface exported as DMA-BUFs (a layer per
//   plane) and imported into Vulkan once;
// - else into memory as I420 for SdlPresenter and the CPU AVC444 combiner,
//   as NVDEC's.
#include "app/vaapi_decoder.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "app/deadline_worker.h"
#include "app/frame_pool.h"
#include "app/nv12.h"
#include "app/vulkan_pictures.h"
#include "codec/h264.h"
#include "codec/h264_dpb.h"
#include "codec/h264_syntax.h"

namespace urdpc {

bool vaapi_is_nvdec_wrapper(const std::string& vendor)
{
    return vendor.rfind("VA-API NVDEC driver", 0) == 0;
}

namespace {

// libva's functions used, loaded once
struct Va
{
#define URDPC_VA_FN(name) decltype(&::name) name = nullptr;
    URDPC_VA_FN(vaGetDisplayDRM)
    URDPC_VA_FN(vaInitialize)
    URDPC_VA_FN(vaTerminate)
    URDPC_VA_FN(vaErrorStr)
    URDPC_VA_FN(vaQueryVendorString)
    URDPC_VA_FN(vaMaxNumProfiles)
    URDPC_VA_FN(vaQueryConfigProfiles)
    URDPC_VA_FN(vaCreateConfig)
    URDPC_VA_FN(vaDestroyConfig)
    URDPC_VA_FN(vaCreateSurfaces)
    URDPC_VA_FN(vaDestroySurfaces)
    URDPC_VA_FN(vaCreateContext)
    URDPC_VA_FN(vaDestroyContext)
    URDPC_VA_FN(vaCreateBuffer)
    URDPC_VA_FN(vaDestroyBuffer)
    URDPC_VA_FN(vaBeginPicture)
    URDPC_VA_FN(vaRenderPicture)
    URDPC_VA_FN(vaEndPicture)
    URDPC_VA_FN(vaSyncSurface)
    URDPC_VA_FN(vaDeriveImage)
    URDPC_VA_FN(vaCreateImage)
    URDPC_VA_FN(vaGetImage)
    URDPC_VA_FN(vaDestroyImage)
    URDPC_VA_FN(vaMapBuffer)
    URDPC_VA_FN(vaUnmapBuffer)
    URDPC_VA_FN(vaSetInfoCallback)  // optional (libva 2.3 on)
    URDPC_VA_FN(vaExportSurfaceHandle)  // optional (libva 2.1 on)
#undef URDPC_VA_FN
    bool ok = false;
};

const Va& va()
{
    static const Va loaded = [] {
        Va v;
        void* lib = dlopen("libva.so.2", RTLD_NOW | RTLD_LOCAL);
        void* drm = lib ? dlopen("libva-drm.so.2", RTLD_NOW | RTLD_LOCAL) : nullptr;
        if (!lib || !drm)
            return v;
        bool ok = true;
#define URDPC_VA_LOAD(l, name) ok = (v.name = reinterpret_cast<decltype(v.name)>(dlsym(l, #name))) != nullptr && ok;
        URDPC_VA_LOAD(drm, vaGetDisplayDRM)
        URDPC_VA_LOAD(lib, vaInitialize)
        URDPC_VA_LOAD(lib, vaTerminate)
        URDPC_VA_LOAD(lib, vaErrorStr)
        URDPC_VA_LOAD(lib, vaQueryVendorString)
        URDPC_VA_LOAD(lib, vaMaxNumProfiles)
        URDPC_VA_LOAD(lib, vaQueryConfigProfiles)
        URDPC_VA_LOAD(lib, vaCreateConfig)
        URDPC_VA_LOAD(lib, vaDestroyConfig)
        URDPC_VA_LOAD(lib, vaCreateSurfaces)
        URDPC_VA_LOAD(lib, vaDestroySurfaces)
        URDPC_VA_LOAD(lib, vaCreateContext)
        URDPC_VA_LOAD(lib, vaDestroyContext)
        URDPC_VA_LOAD(lib, vaCreateBuffer)
        URDPC_VA_LOAD(lib, vaDestroyBuffer)
        URDPC_VA_LOAD(lib, vaBeginPicture)
        URDPC_VA_LOAD(lib, vaRenderPicture)
        URDPC_VA_LOAD(lib, vaEndPicture)
        URDPC_VA_LOAD(lib, vaSyncSurface)
        URDPC_VA_LOAD(lib, vaDeriveImage)
        URDPC_VA_LOAD(lib, vaCreateImage)
        URDPC_VA_LOAD(lib, vaGetImage)
        URDPC_VA_LOAD(lib, vaDestroyImage)
        URDPC_VA_LOAD(lib, vaMapBuffer)
        URDPC_VA_LOAD(lib, vaUnmapBuffer)
#undef URDPC_VA_LOAD
        v.vaSetInfoCallback = reinterpret_cast<decltype(v.vaSetInfoCallback)>(dlsym(lib, "vaSetInfoCallback"));
        v.vaExportSurfaceHandle =
            reinterpret_cast<decltype(v.vaExportSurfaceHandle)>(dlsym(lib, "vaExportSurfaceHandle"));
        v.ok = ok;
        return v;
    }();
    return loaded;
}

// Render nodes whose driver hung in this process (a vaSyncSurface that
// never returned): not opened again.
std::mutex hung_mx;
std::set<std::string> hung_paths;

bool hung_before(const std::string& path)
{
    std::lock_guard lk(hung_mx);
    return hung_paths.count(path) != 0;
}

// A render node with a display that decodes H.264.
struct Device
{
    int fd = -1;
    VADisplay dpy = nullptr;
    std::string path;
    std::string vendor;
    std::vector<VAProfile> profiles;

    Device() = default;
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Device(Device&& o) noexcept { *this = std::move(o); }
    Device& operator=(Device&& o) noexcept
    {
        std::swap(fd, o.fd);
        std::swap(dpy, o.dpy);
        path.swap(o.path);
        vendor.swap(o.vendor);
        profiles.swap(o.profiles);
        return *this;
    }
    ~Device()
    {
        if (dpy)
            va().vaTerminate(dpy);
        if (fd >= 0)
            ::close(fd);
    }
    bool has(VAProfile p) const
    {
        for (VAProfile q : profiles)
            if (q == p)
                return true;
        return false;
    }
};

std::optional<Device> open_device(const std::string& path, bool nvdec_wrapper_ok)
{
    const Va& v = va();
    Device d;
    if (hung_before(path))
        return std::nullopt;
    d.path = path;
    d.fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (d.fd < 0)
        return std::nullopt;
    d.dpy = v.vaGetDisplayDRM(d.fd);
    if (!d.dpy)
        return std::nullopt;
    if (v.vaSetInfoCallback)  // libva's chatter ("libva info: ...") is not ours to print
        v.vaSetInfoCallback(d.dpy, [](void*, const char*) {}, nullptr);
    int major = 0, minor = 0;
    // failed (no driver for the GPU, a driver that cannot start): the display
    // is still libva's to free, by vaTerminate in ~Device
    if (v.vaInitialize(d.dpy, &major, &minor) != VA_STATUS_SUCCESS)
        return std::nullopt;
    if (const char* s = v.vaQueryVendorString(d.dpy))
        d.vendor = s;
    if (!nvdec_wrapper_ok && vaapi_is_nvdec_wrapper(d.vendor))
        return std::nullopt;
    d.profiles.resize(static_cast<size_t>(std::max(v.vaMaxNumProfiles(d.dpy), 0)));
    int n = 0;
    if (v.vaQueryConfigProfiles(d.dpy, d.profiles.data(), &n) != VA_STATUS_SUCCESS)
        n = 0;
    d.profiles.resize(static_cast<size_t>(std::max(n, 0)));
    if (!d.has(VAProfileH264High) && !d.has(VAProfileH264Main) && !d.has(VAProfileH264ConstrainedBaseline))
        return std::nullopt;
    return d;
}

std::optional<Device> find_device(std::string* err)
{
    if (const char* path = std::getenv("URDPC_VA_DEVICE")) {
        if (auto d = open_device(path, true))
            return d;
        *err = std::string("VA-API: ") + path +
               (hung_before(path) ? "'s driver hung before" : " does not decode H.264");
        return std::nullopt;
    }
    for (int i = 128; i < 192; i++)
        if (auto d = open_device("/dev/dri/renderD" + std::to_string(i), false))
            return d;
    *err = "VA-API: no GPU here decodes H.264";
    return std::nullopt;
}

// libva's va_drmcommon.h (not in the headers we carry; a stable ABI)
constexpr uint32_t kMemTypeDrmPrime2 = 0x40000000;  // VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2
struct DrmPrimeDescriptor
{
    uint32_t fourcc, width, height, num_objects;
    struct
    {
        int fd;
        uint32_t size;
        uint64_t drm_format_modifier;
    } objects[4];
    uint32_t num_layers;
    struct
    {
        uint32_t drm_format, num_planes;
        uint32_t object_index[4], offset[4], pitch[4];
    } layers[4];
};
constexpr uint32_t fourcc(char a, char b, char c, char d)
{
    return static_cast<uint32_t>(a) | static_cast<uint32_t>(b) << 8 | static_cast<uint32_t>(c) << 16 |
           static_cast<uint32_t>(d) << 24;
}
constexpr uint32_t kDrmR8 = fourcc('R', '8', ' ', ' ');
constexpr uint32_t kDrmGR88 = fourcc('G', 'R', '8', '8');

// the Vulkan presenter's device, if it lives and is this render node's GPU
// and imports DMA-BUFs
const vk::Device* vulkan_target(int va_fd)
{
    if (!vk::gpu_pictures() || !va().vaExportSurfaceHandle)
        return nullptr;
    const vk::Device* d = vk::device_if_made();
    struct stat st{};
    if (!d || !d->dma_buf || !d->has_render_node || fstat(va_fd, &st) != 0 ||
        static_cast<int64_t>(major(st.st_rdev)) != d->render_major ||
        static_cast<int64_t>(minor(st.st_rdev)) != d->render_minor)
        return nullptr;
    return d;
}

// a surface's two planes imported into Vulkan (read only)
struct Imported
{
    VkImage image[2] = {};
    VkDeviceMemory mem[2] = {};
};

// vaSyncSurface with a deadline. libva cannot cancel a call, and a driver
// may never return: nvidia-vaapi-driver 0.0.8 waits for a surface without a
// time limit, and it is never signalled when the driver fails to export the
// decoded picture (its EGL backend on driver 580: "CUDA ERROR 'invalid
// resource handle'"). The call is made on a thread of its own (named
// urdpc-va-sync, deadline_worker.h); one that has not returned in time is
// cancelled: the wait that never ends is a cancellation point there
// (pthread_cond_wait), the thread unwinds and frees what it holds. Elsewhere
// the cancel stays pending, the thread is left in the call. The display is
// left as it is either way.
class Syncer
{
public:
    static constexpr auto kDeadline = std::chrono::seconds(3);

    explicit Syncer(VADisplay dpy) : dpy_(dpy) {}

    // nullopt: no answer within the deadline (the thread is still in the call)
    std::optional<VAStatus> sync(VASurfaceID surface)
    {
        if (!worker_.run([dpy = dpy_, surface, r = result_] { *r = va().vaSyncSurface(dpy, surface); }, kDeadline))
            return std::nullopt;
        return *result_;
    }

private:
    VADisplay dpy_;
    std::shared_ptr<VAStatus> result_ = std::make_shared<VAStatus>(VA_STATUS_SUCCESS);  // the job's too
    DeadlineWorker worker_{"urdpc-va-sync", true};
};

std::atomic<uint64_t> next_va_id{1};
std::atomic<uint64_t> next_va_serial{1};

// surfaces beyond what the stream needs (H264Dpb::surfaces): the GPU may
// still read a picture just given out while the next ones are decoded
constexpr uint32_t kSpareSurfaces = 2;

class VaapiDecoder final : public VideoDecoder
{
public:
    VaapiDecoder(Device dev, VideoRange range)
        : v_(va()), dev_(std::move(dev)), range_(range), vk_(vulkan_target(dev_.fd))
    {
        if (vk_) {
            vk_pool_ = std::make_shared<vk::PicturePool>(*vk_, vk::Picture::Format::Nv12, false);
            vk_shot_ = std::make_unique<vk::OneShot>(*vk_);
        }
    }

    ~VaapiDecoder() override
    {
        if (hung_) {
            // the driver is inside a call on this display: nothing of it is
            // touched again (freeing could block as well), all of it is left
            new Device(std::move(dev_));
            imports_.clear();
        } else {
            close_context();
        }
        vk_shot_.reset();
    }

    bool hung() const override { return hung_; }

    std::string name() const override { return "VA-API (" + dev_.vendor + (vk_ ? ", to Vulkan" : "") + ")"; }

    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        *out = {};
        if (!hung_ && hung_before(dev_.path))
            hung_ = true;  // another decoder on the device found it hung
        if (annexb.empty() || hung_)
            return false;
        bool ok = true;
        for (const ByteView unit : split_annexb(annexb)) {
            switch (unit[0] & 0x1F) {
            case kNalSps:
                if (auto s = parse_sps(unit)) {
                    tagged_full_ = sps_full_range(unit);
                    const auto m = sps_matrix(unit);
                    bt601_ = m && (*m == 5 || *m == 6);  // else BT.709, as RDP's AVC is
                    sps_[s->sps_id] = *s;
                } else {
                    ok = false;
                }
                break;
            case kNalPps: {
                const auto sid = pps_sps_id(unit);
                const auto it = sid ? sps_.find(*sid) : sps_.end();
                if (it == sps_.end()) {
                    ok = false;
                    break;
                }
                if (auto p = parse_pps(unit, it->second))
                    pps_[p->pps_id] = *p;
                else
                    ok = false;
                break;
            }
            case kNalSlice:
            case kNalIdr:
                if (!slice(unit))
                    ok = false;
                break;
            default: break;
            }
            if (!ok)
                break;
        }
        if (ok && open_)
            ok = finish();
        if (!ok) {
            abandon();
            return false;
        }
        // one picture per call: where several are due at once (an IDR
        // picture after reordered ones), the last
        const std::vector<int> due = dpb_.take_output();
        if (due.empty())
            return true;
        return copy_out(due.back(), out);
    }

private:
    struct Slice
    {
        ByteView unit;
        H264SliceHeader h;
    };

    // a slice: starts a picture, or adds to the one open
    bool slice(ByteView unit)
    {
        const auto pid = slice_pps_id(unit);
        const auto pit = pid ? pps_.find(*pid) : pps_.end();
        if (pit == pps_.end())
            return false;
        const auto sit = sps_.find(pit->second.sps_id);
        if (sit == sps_.end())
            return false;
        auto h = parse_slice_header(unit, sit->second, pit->second);
        if (!h)
            return false;
        if (open_ && h->first_mb_in_slice == 0 && !finish())
            return false;
        if (!open_ && !begin(sit->second, pit->second, *h))
            return false;
        slices_.push_back({unit, std::move(*h)});
        return true;
    }

    bool begin(const H264Sps& sps, const H264Pps& pps, const H264SliceHeader& h)
    {
        if (sps.chroma_format_idc != 1 || sps.bit_depth_luma_minus8 || sps.bit_depth_chroma_minus8 ||
            !sps.frame_mbs_only) {
            if (!refused_)
                std::fprintf(stderr, "urdpc: VA-API: only 8-bit 4:2:0 frames are decoded\n");
            refused_ = true;
            return false;
        }
        if (!context_for(sps))
            return false;
        int surface = -1;
        const int count = static_cast<int>(surfaces_.size());
        for (int i = 0; i < count; i++) {
            const int s = (next_surface_ + i) % count;
            if (!dpb_.holds(s)) {
                surface = s;
                break;
            }
        }
        if (surface < 0 || !dpb_.begin(sps, h, surface))
            return false;
        next_surface_ = (surface + 1) % count;
        sps_now_ = sps;
        pps_now_ = pps;
        open_ = true;
        return true;
    }

    // the context (and surfaces) for the SPS's profile, size and picture buffer
    bool context_for(const H264Sps& sps)
    {
        VAProfile profile = VAProfileH264High;
        if (sps.profile_idc == 66 && dev_.has(VAProfileH264ConstrainedBaseline))
            profile = VAProfileH264ConstrainedBaseline;
        else if ((sps.profile_idc == 66 || sps.profile_idc == 77) && dev_.has(VAProfileH264Main))
            profile = VAProfileH264Main;
        else if (sps.profile_idc != 66 && sps.profile_idc != 77 && sps.profile_idc != 100)
            return false;  // High 10, 4:2:2, 4:4:4 and the rest: not decoded
        if (!dev_.has(profile))
            profile = VAProfileH264High;
        const uint32_t w = sps.width_mbs() * 16, h = sps.height_mbs() * 16;
        const uint32_t count = H264Dpb::surfaces(sps) + kSpareSurfaces;
        if (context_ != VA_INVALID_ID && profile == profile_ && w == coded_w_ && h == coded_h_ &&
            count <= surfaces_.size())
            return true;
        close_context();
        VAConfigAttrib attr{};
        attr.type = VAConfigAttribRTFormat;
        attr.value = VA_RT_FORMAT_YUV420;
        VAStatus st = v_.vaCreateConfig(dev_.dpy, profile, VAEntrypointVLD, &attr, 1, &config_);
        if (st == VA_STATUS_SUCCESS) {
            surfaces_.assign(count, VA_INVALID_SURFACE);
            next_surface_ = 0;
            st = v_.vaCreateSurfaces(dev_.dpy, VA_RT_FORMAT_YUV420, w, h, surfaces_.data(), count, nullptr, 0);
            if (st != VA_STATUS_SUCCESS)
                surfaces_.clear();
        }
        if (st == VA_STATUS_SUCCESS)
            st = v_.vaCreateContext(dev_.dpy, config_, static_cast<int>(w), static_cast<int>(h), VA_PROGRESSIVE,
                                    surfaces_.data(), static_cast<int>(count), &context_);
        if (st != VA_STATUS_SUCCESS) {
            std::fprintf(stderr, "urdpc: VA-API: cannot decode %ux%u (%s)\n", w, h, v_.vaErrorStr(st));
            context_ = VA_INVALID_ID;
            close_context();
            return false;
        }
        profile_ = profile;
        coded_w_ = w;
        coded_h_ = h;
        id_ = next_va_id++;
        dpb_.reset();
        return true;
    }

    void close_context()
    {
        drop_imports();
        if (image_.image_id != VA_INVALID_ID) {
            v_.vaDestroyImage(dev_.dpy, image_.image_id);
            image_.image_id = VA_INVALID_ID;
        }
        if (context_ != VA_INVALID_ID)
            v_.vaDestroyContext(dev_.dpy, context_);
        context_ = VA_INVALID_ID;
        if (!surfaces_.empty())
            v_.vaDestroySurfaces(dev_.dpy, surfaces_.data(), static_cast<int>(surfaces_.size()));
        surfaces_.clear();
        if (config_ != VA_INVALID_ID)
            v_.vaDestroyConfig(dev_.dpy, config_);
        config_ = VA_INVALID_ID;
        coded_w_ = coded_h_ = 0;
    }

    VAPictureH264 picture(const H264Dpb::Frame* f) const
    {
        VAPictureH264 p{};
        if (!f || f->surface < 0) {
            p.picture_id = VA_INVALID_SURFACE;
            p.flags = VA_PICTURE_H264_INVALID;
            return p;
        }
        p.picture_id = surfaces_[static_cast<size_t>(f->surface)];
        p.frame_idx = f->long_term ? f->long_term_frame_idx : f->frame_num;
        p.flags = f->long_term ? VA_PICTURE_H264_LONG_TERM_REFERENCE
                               : f->short_term ? VA_PICTURE_H264_SHORT_TERM_REFERENCE : 0;
        p.TopFieldOrderCnt = f->top_poc;
        p.BottomFieldOrderCnt = f->bottom_poc;
        return p;
    }

    bool buffer(VABufferType type, unsigned size, const void* data)
    {
        VABufferID id = VA_INVALID_ID;
        if (v_.vaCreateBuffer(dev_.dpy, context_, type, size, 1, const_cast<void*>(data), &id) != VA_STATUS_SUCCESS)
            return false;
        buffers_.push_back(id);
        return true;
    }

    // the open picture's slices to the GPU
    bool finish()
    {
        open_ = false;
        const H264Sps& s = sps_now_;
        const H264Pps& p = pps_now_;
        const H264SliceHeader& first = slices_.front().h;
        VAPictureParameterBufferH264 pic{};
        const H264Dpb::Frame& cur = dpb_.current();
        pic.CurrPic.picture_id = surfaces_[static_cast<size_t>(cur.surface)];
        pic.CurrPic.frame_idx = first.frame_num;
        pic.CurrPic.flags = first.nal_ref_idc ? VA_PICTURE_H264_SHORT_TERM_REFERENCE : 0;
        pic.CurrPic.TopFieldOrderCnt = cur.top_poc;
        pic.CurrPic.BottomFieldOrderCnt = cur.bottom_poc;
        const auto refs = dpb_.references();
        for (size_t i = 0; i < 16; i++)
            pic.ReferenceFrames[i] = picture(i < refs.size() ? refs[i] : nullptr);
        pic.picture_width_in_mbs_minus1 = static_cast<uint16_t>(s.width_mbs() - 1);
        pic.picture_height_in_mbs_minus1 = static_cast<uint16_t>(s.height_mbs() - 1);
        pic.bit_depth_luma_minus8 = static_cast<uint8_t>(s.bit_depth_luma_minus8);
        pic.bit_depth_chroma_minus8 = static_cast<uint8_t>(s.bit_depth_chroma_minus8);
        pic.num_ref_frames = static_cast<uint8_t>(s.max_num_ref_frames);
        auto& sf = pic.seq_fields.bits;
        sf.chroma_format_idc = s.chroma_format_idc & 3u;  // the parser checked the ranges
        sf.residual_colour_transform_flag = s.separate_colour_plane;
        sf.gaps_in_frame_num_value_allowed_flag = s.gaps_in_frame_num_allowed;
        sf.frame_mbs_only_flag = s.frame_mbs_only;
        sf.mb_adaptive_frame_field_flag = s.mb_adaptive_frame_field;
        sf.direct_8x8_inference_flag = s.direct_8x8_inference;
        sf.MinLumaBiPredSize8x8 = s.level_idc >= 31;
        sf.log2_max_frame_num_minus4 = s.log2_max_frame_num_minus4 & 15u;
        sf.pic_order_cnt_type = s.poc_type & 3u;
        sf.log2_max_pic_order_cnt_lsb_minus4 = s.log2_max_poc_lsb_minus4 & 15u;
        sf.delta_pic_order_always_zero_flag = s.delta_pic_order_always_zero;
        pic.pic_init_qp_minus26 = static_cast<int8_t>(p.pic_init_qp_minus26);
        pic.pic_init_qs_minus26 = static_cast<int8_t>(p.pic_init_qs_minus26);
        pic.chroma_qp_index_offset = static_cast<int8_t>(p.chroma_qp_index_offset);
        pic.second_chroma_qp_index_offset = static_cast<int8_t>(p.second_chroma_qp_index_offset);
        auto& pf = pic.pic_fields.bits;
        pf.entropy_coding_mode_flag = p.entropy_coding_mode;
        pf.weighted_pred_flag = p.weighted_pred;
        pf.weighted_bipred_idc = p.weighted_bipred_idc & 3u;
        pf.transform_8x8_mode_flag = p.transform_8x8_mode;
        pf.field_pic_flag = first.field_pic;
        pf.constrained_intra_pred_flag = p.constrained_intra_pred;
        pf.pic_order_present_flag = p.bottom_field_pic_order_in_frame_present;
        pf.deblocking_filter_control_present_flag = p.deblocking_filter_control_present;
        pf.redundant_pic_cnt_present_flag = p.redundant_pic_cnt_present;
        pf.reference_pic_flag = first.nal_ref_idc != 0;
        pic.frame_num = static_cast<uint16_t>(first.frame_num);

        // the lists as sent are in zigzag order; VA-API takes them in raster order
        static constexpr uint8_t kZigzag4[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};
        static constexpr uint8_t kZigzag8[64] = {
            0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
            41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
            30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
        VAIQMatrixBufferH264 iq{};
        for (size_t i = 0; i < 6; i++)
            for (size_t j = 0; j < 16; j++)
                iq.ScalingList4x4[i][kZigzag4[j]] = p.scaling.l4[i][j];
        for (size_t i = 0; i < 2; i++)
            for (size_t j = 0; j < 64; j++)
                iq.ScalingList8x8[i][kZigzag8[j]] = p.scaling.l8[i][j];

        buffers_.clear();
        bool ok = buffer(VAPictureParameterBufferType, sizeof pic, &pic) &&
                  buffer(VAIQMatrixBufferType, sizeof iq, &iq);
        std::vector<const H264Dpb::Frame*> lists[2];
        for (size_t k = 0; ok && k < slices_.size(); k++) {
            const H264SliceHeader& h = slices_[k].h;
            if (!dpb_.lists(h, &lists[0], &lists[1])) {
                ok = false;
                break;
            }
            VASliceParameterBufferH264 sp{};
            sp.slice_data_size = static_cast<uint32_t>(slices_[k].unit.size());
            sp.slice_data_offset = 0;
            sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
            sp.slice_data_bit_offset = static_cast<uint16_t>(h.header_bits);
            sp.first_mb_in_slice = static_cast<uint16_t>(h.first_mb_in_slice);
            sp.slice_type = static_cast<uint8_t>(h.slice_type);
            sp.direct_spatial_mv_pred_flag = h.direct_spatial_mv_pred;
            sp.num_ref_idx_l0_active_minus1 = h.is_intra() ? 0 : static_cast<uint8_t>(h.num_ref_idx_active_minus1[0]);
            sp.num_ref_idx_l1_active_minus1 = h.is_b() ? static_cast<uint8_t>(h.num_ref_idx_active_minus1[1]) : 0;
            sp.cabac_init_idc = static_cast<uint8_t>(h.cabac_init_idc);
            sp.slice_qp_delta = static_cast<int8_t>(h.slice_qp_delta);
            sp.disable_deblocking_filter_idc = static_cast<uint8_t>(h.disable_deblocking_filter_idc);
            sp.slice_alpha_c0_offset_div2 = static_cast<int8_t>(h.slice_alpha_c0_offset_div2);
            sp.slice_beta_offset_div2 = static_cast<int8_t>(h.slice_beta_offset_div2);
            for (size_t i = 0; i < 32; i++) {
                sp.RefPicList0[i] = picture(i < lists[0].size() ? lists[0][i] : nullptr);
                sp.RefPicList1[i] = picture(i < lists[1].size() ? lists[1][i] : nullptr);
            }
            if (h.weights_present) {
                const PredWeights& w = h.weights;
                sp.luma_log2_weight_denom = static_cast<uint8_t>(w.luma_log2_denom);
                sp.chroma_log2_weight_denom = static_cast<uint8_t>(w.chroma_log2_denom);
                for (int list = 0; list < 2; list++) {
                    uint8_t luma_flag = 0, chroma_flag = 0;
                    int16_t* lw = list ? sp.luma_weight_l1 : sp.luma_weight_l0;
                    int16_t* lo = list ? sp.luma_offset_l1 : sp.luma_offset_l0;
                    auto* cw = list ? sp.chroma_weight_l1 : sp.chroma_weight_l0;
                    auto* co = list ? sp.chroma_offset_l1 : sp.chroma_offset_l0;
                    const auto& entries = w.l[list];
                    for (size_t i = 0; i < entries.size() && i < 32; i++) {
                        if (entries[i].luma_flag)
                            luma_flag = 1;
                        if (entries[i].chroma_flag)
                            chroma_flag = 1;
                        lw[i] = entries[i].luma_weight;
                        lo[i] = entries[i].luma_offset;
                        for (int j = 0; j < 2; j++) {
                            cw[i][j] = entries[i].chroma_weight[j];
                            co[i][j] = entries[i].chroma_offset[j];
                        }
                    }
                    (list ? sp.luma_weight_l1_flag : sp.luma_weight_l0_flag) = luma_flag;
                    (list ? sp.chroma_weight_l1_flag : sp.chroma_weight_l0_flag) = chroma_flag;
                }
            }
            ok = buffer(VASliceParameterBufferType, sizeof sp, &sp) &&
                 buffer(VASliceDataBufferType, sp.slice_data_size, slices_[k].unit.data());
        }
        const VASurfaceID target = pic.CurrPic.picture_id;
        VAStatus st = VA_STATUS_SUCCESS;
        if (ok) {
            st = v_.vaBeginPicture(dev_.dpy, context_, target);
            if (st == VA_STATUS_SUCCESS) {
                st = v_.vaRenderPicture(dev_.dpy, context_, buffers_.data(), static_cast<int>(buffers_.size()));
                const VAStatus end = v_.vaEndPicture(dev_.dpy, context_);
                if (st == VA_STATUS_SUCCESS)
                    st = end;
            }
            ok = st == VA_STATUS_SUCCESS;
            if (!ok)
                std::fprintf(stderr, "urdpc: VA-API: cannot decode a picture (%s)\n", v_.vaErrorStr(st));
        }
        for (VABufferID b : buffers_)
            v_.vaDestroyBuffer(dev_.dpy, b);
        buffers_.clear();
        slices_.clear();
        if (!ok)
            return false;
        dpb_.end();
        return true;
    }

    // after an error: nothing kept, the next IDR picture starts again
    void abandon()
    {
        open_ = false;
        slices_.clear();
        dpb_.reset();
    }

    bool copy_out(int index, DecodedPicture* out)
    {
        const VASurfaceID surface = surfaces_[static_cast<size_t>(index)];
        const auto synced = syncer_.sync(surface);
        if (!synced) {
            std::fprintf(stderr, "urdpc: VA-API: %s (%s) did not finish a picture in %d s: its driver hangs, not used again\n",
                         dev_.path.c_str(), dev_.vendor.c_str(), static_cast<int>(Syncer::kDeadline.count()));
            hung_ = true;
            std::lock_guard lk(hung_mx);
            hung_paths.insert(dev_.path);
            return false;
        }
        if (*synced != VA_STATUS_SUCCESS)
            return false;
        if (vk_) {
            if (copy_to_vulkan(surface, out))
                return true;
            std::fprintf(stderr, "urdpc: VA-API: pictures to Vulkan failed; through memory\n");
            drop_imports();
            vk_ = nullptr;
        }
        VAImage img{};
        img.image_id = VA_INVALID_ID;
        bool derived = false;
        if (derive_ && v_.vaDeriveImage(dev_.dpy, surface, &img) == VA_STATUS_SUCCESS &&
            img.format.fourcc == VA_FOURCC_NV12) {
            derived = true;
        } else {
            if (img.image_id != VA_INVALID_ID)
                v_.vaDestroyImage(dev_.dpy, img.image_id);
            derive_ = false;  // asked once: copies by the GPU from now on
            if (image_.image_id == VA_INVALID_ID) {
                VAImageFormat f{};
                f.fourcc = VA_FOURCC_NV12;
                f.byte_order = VA_LSB_FIRST;
                f.bits_per_pixel = 12;
                if (v_.vaCreateImage(dev_.dpy, &f, static_cast<int>(coded_w_), static_cast<int>(coded_h_), &image_) !=
                    VA_STATUS_SUCCESS) {
                    image_.image_id = VA_INVALID_ID;
                    return false;
                }
            }
            if (v_.vaGetImage(dev_.dpy, surface, 0, 0, coded_w_, coded_h_, image_.image_id) != VA_STATUS_SUCCESS)
                return false;
            img = image_;
        }
        void* mapped = nullptr;
        const bool ok = v_.vaMapBuffer(dev_.dpy, img.buf, &mapped) == VA_STATUS_SUCCESS;
        if (ok) {
            copy_picture(static_cast<const uint8_t*>(mapped), img, out);
            v_.vaUnmapBuffer(dev_.dpy, img.buf);
        }
        if (derived)
            v_.vaDestroyImage(dev_.dpy, img.image_id);
        return ok;
    }

    void drop_imports()
    {
        if (!vk_)
            return;
        for (auto& [s, im] : imports_)
            for (int i = 0; i < 2; i++) {
                if (im.image[i])
                    vk_->vkDestroyImage(vk_->dev, im.image[i], nullptr);
                if (im.mem[i])
                    vk_->vkFreeMemory(vk_->dev, im.mem[i], nullptr);
            }
        imports_.clear();
    }

    // the surface's planes as Vulkan images: exported as DMA-BUFs (a layer
    // per plane: R8 and GR88) and imported, the first time it is shown
    const Imported* import(VASurfaceID surface)
    {
        if (auto it = imports_.find(surface); it != imports_.end())
            return &it->second;
        DrmPrimeDescriptor desc{};
        if (v_.vaExportSurfaceHandle(dev_.dpy, surface, kMemTypeDrmPrime2,
                                     VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                     &desc) != VA_STATUS_SUCCESS)
            return nullptr;
        Imported im;
        bool ok = desc.num_layers == 2 && desc.layers[0].drm_format == kDrmR8 &&
                  desc.layers[1].drm_format == kDrmGR88 && desc.layers[0].num_planes == 1 &&
                  desc.layers[1].num_planes == 1;
        for (uint32_t i = 0; i < 2 && ok; i++) {
            const auto& layer = desc.layers[i];
            const auto& obj = desc.objects[layer.object_index[0]];
            VkSubresourceLayout pl{};
            pl.offset = layer.offset[0];
            pl.rowPitch = layer.pitch[0];
            VkImageDrmFormatModifierExplicitCreateInfoEXT mod{
                VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
            mod.drmFormatModifier = obj.drm_format_modifier;
            mod.drmFormatModifierPlaneCount = 1;
            mod.pPlaneLayouts = &pl;
            VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
            ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            ext.pNext = &mod;
            VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ic.pNext = &ext;
            ic.imageType = VK_IMAGE_TYPE_2D;
            ic.format = i ? VK_FORMAT_R8G8_UNORM : VK_FORMAT_R8_UNORM;
            ic.extent = {i ? (coded_w_ + 1) / 2 : coded_w_, i ? (coded_h_ + 1) / 2 : coded_h_, 1};
            ic.mipLevels = 1;
            ic.arrayLayers = 1;
            ic.samples = VK_SAMPLE_COUNT_1_BIT;
            ic.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            ic.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vk_->vkCreateImage(vk_->dev, &ic, nullptr, &im.image[i]) != VK_SUCCESS) {
                im.image[i] = VK_NULL_HANDLE;
                ok = false;
                break;
            }
            const int fd = ::dup(obj.fd);  // Vulkan's once imported
            VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
            VkMemoryRequirements mr{};
            vk_->vkGetImageMemoryRequirements(vk_->dev, im.image[i], &mr);
            if (fd < 0 || vk_->vkGetMemoryFdPropertiesKHR(vk_->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd,
                                                          &fp) != VK_SUCCESS) {
                if (fd >= 0)
                    ::close(fd);
                ok = false;
                break;
            }
            const int type = vk_->memory_type(mr.memoryTypeBits & fp.memoryTypeBits, 0);
            VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
            ded.image = im.image[i];
            VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
            imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            imp.fd = fd;
            imp.pNext = &ded;
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ma.pNext = &imp;
            ma.allocationSize = std::max<VkDeviceSize>(mr.size, obj.size);
            ma.memoryTypeIndex = static_cast<uint32_t>(type);
            if (type < 0 || vk_->vkAllocateMemory(vk_->dev, &ma, nullptr, &im.mem[i]) != VK_SUCCESS) {
                ::close(fd);
                im.mem[i] = VK_NULL_HANDLE;
                ok = false;
                break;
            }
            ok = vk_->vkBindImageMemory(vk_->dev, im.image[i], im.mem[i], 0) == VK_SUCCESS;
        }
        for (uint32_t i = 0; i < desc.num_objects && i < 4; i++)
            ::close(desc.objects[i].fd);
        if (!ok) {
            for (int i = 0; i < 2; i++) {
                if (im.image[i])
                    vk_->vkDestroyImage(vk_->dev, im.image[i], nullptr);
                if (im.mem[i])
                    vk_->vkFreeMemory(vk_->dev, im.mem[i], nullptr);
            }
            return nullptr;
        }
        return &imports_.emplace(surface, im).first->second;
    }

    // the decoded (synced) surface copied into a Vulkan picture by the GPU
    bool copy_to_vulkan(VASurfaceID surface, DecodedPicture* out)
    {
        const Imported* im = import(surface);
        const uint32_t w = sps_now_.width(), h = sps_now_.height();
        std::shared_ptr<vk::Picture> p = im ? vk_pool_->take(w, h) : nullptr;
        if (!p)
            return false;
        // the cropped picture's corner: frame_crop_left/top_offset, in pixels
        const int32_t x0 = sps_now_.frame_cropping ? 2 * static_cast<int32_t>(sps_now_.crop_left) : 0;
        const int32_t y0 = sps_now_.frame_cropping ? 2 * static_cast<int32_t>(sps_now_.crop_top) : 0;
        const uint32_t foreign = VK_QUEUE_FAMILY_FOREIGN_EXT;
        const bool ok = vk_shot_->run([&](VkCommandBuffer cmd) {
            for (int i = 0; i < 2; i++) {
                // from the video driver (another queue family's)
                vk::image_barrier(*vk_, cmd, im->image[i], VK_IMAGE_LAYOUT_GENERAL,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, foreign, vk_->family);
                VkImageCopy c{};
                c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                c.srcOffset = {i ? x0 / 2 : x0, i ? y0 / 2 : y0, 0};
                c.extent = {i ? (w + 1) / 2 : w, i ? (h + 1) / 2 : h, 1};
                vk_->vkCmdCopyImage(cmd, im->image[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p->image[i],
                                    VK_IMAGE_LAYOUT_GENERAL, 1, &c);
                // and back to it, for its next decode into the surface
                vk::image_barrier(*vk_, cmd, im->image[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                  VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, vk_->family, foreign);
            }
        });
        if (!ok)
            return false;
        const bool full = range_ == VideoRange::Auto ? tagged_full_.value_or(true) : range_ == VideoRange::Full;
        *out = vk::decoded(std::move(p), w, h, id_, full, bt601_);
        return true;
    }

    void copy_picture(const uint8_t* base, const VAImage& img, DecodedPicture* out)
    {
        const size_t w = sps_now_.width(), h = sps_now_.height();
        const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        // the cropped picture's corner: frame_crop_left/top_offset, in pixels
        const size_t x0 = sps_now_.frame_cropping ? 2 * sps_now_.crop_left : 0;
        const size_t y0 = sps_now_.frame_cropping ? 2 * sps_now_.crop_top : 0;
        std::shared_ptr<Frame> f = pool_->take(w * h + 2 * cw * ch);
        uint8_t* y = f->data.data();
        uint8_t* u = y + w * h;
        uint8_t* v = u + cw * ch;
        const uint8_t* sy = base + img.offsets[0] + y0 * img.pitches[0] + x0;
        for (size_t r = 0; r < h; r++)
            std::memcpy(y + r * w, sy + r * img.pitches[0], w);
        const uint8_t* suv = base + img.offsets[1] + (y0 / 2) * img.pitches[1] + x0;
        for (size_t r = 0; r < ch; r++)
            split_chroma(suv + r * img.pitches[1], u + r * cw, v + r * cw, cw);
        const bool full = range_ == VideoRange::Auto ? tagged_full_.value_or(true) : range_ == VideoRange::Full;
        f->plane[0] = y;
        f->plane[1] = u;
        f->plane[2] = v;
        f->stride[0] = static_cast<int>(w);
        f->stride[1] = f->stride[2] = static_cast<int>(cw);
        f->serial = next_va_serial++;
        out->kind = DecodedPicture::Kind::I420;
        out->width = static_cast<uint32_t>(w);
        out->height = static_cast<uint32_t>(h);
        out->surface = id_;
        out->full_range = full;
        out->bt601 = bt601_;
        out->handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(f));
    }

    const Va& v_;
    Device dev_;
    VideoRange range_;
    std::map<uint32_t, H264Sps> sps_;
    std::map<uint32_t, H264Pps> pps_;
    H264Sps sps_now_;
    H264Pps pps_now_;
    H264Dpb dpb_;
    std::vector<Slice> slices_;
    std::vector<VABufferID> buffers_;
    bool open_ = false;
    bool refused_ = false;
    VAProfile profile_ = VAProfileNone;
    VAConfigID config_ = VA_INVALID_ID;
    VAContextID context_ = VA_INVALID_ID;
    std::vector<VASurfaceID> surfaces_;  // the context's, empty without one
    int next_surface_ = 0;
    uint32_t coded_w_ = 0, coded_h_ = 0;
    VAImage image_ = [] {
        VAImage i{};
        i.image_id = VA_INVALID_ID;
        return i;
    }();
    // the surface mapped where the driver allows it, else copied by the GPU
    // into an image; URDPC_VA_NO_DERIVE: always copied (A/B)
    bool derive_ = std::getenv("URDPC_VA_NO_DERIVE") == nullptr;
    uint64_t id_ = 0;
    std::optional<bool> tagged_full_;
    bool bt601_ = false;
    std::shared_ptr<FramePool> pool_ = std::make_shared<FramePool>();
    const vk::Device* vk_ = nullptr;  // pictures to Vulkan
    std::shared_ptr<vk::PicturePool> vk_pool_;
    std::unique_ptr<vk::OneShot> vk_shot_;
    std::map<VASurfaceID, Imported> imports_;  // of this context's surfaces
    Syncer syncer_{dev_.dpy};
    bool hung_ = false;
};

}  // namespace

std::unique_ptr<VideoDecoder> make_vaapi_decoder(std::string* err, VideoRange range)
{
    if (std::getenv("URDPC_NO_VAAPI")) {  // A/B
        *err = "VA-API: off (URDPC_NO_VAAPI)";
        return nullptr;
    }
    if (!va().ok) {
        *err = "VA-API: no libva (libva.so.2, libva-drm.so.2)";
        return nullptr;
    }
    auto dev = find_device(err);
    if (!dev)
        return nullptr;
    return std::make_unique<VaapiDecoder>(std::move(*dev), range);
}

}  // namespace urdpc
