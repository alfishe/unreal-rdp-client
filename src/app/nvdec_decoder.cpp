// SPDX-License-Identifier: GPL-3.0-or-later
// NVIDIA's hardware decoder (NVDEC, through the driver's cuvid API), Linux.
//
// The driver's libraries (libcuda.so.1, libnvcuvid.so.1) are loaded when
// the first decoder is made (3rdparty/nv-codec-headers' loader), nothing is
// linked: urdpc runs where there is no NVIDIA driver, the other decoders
// decode there.
//
// NVDEC's own parser splits the stream; a picture is shown as soon as it is
// decoded (no display delay: RDP's AVC has no reordering). The picture, NV12
// in the GPU's memory, is copied:
// - while the Vulkan presenter lives on this same GPU (vulkan_pictures.h):
//   on the GPU into a picture of its device (Kind::Vulkan), whose images
//   CUDA imports as external memory (once per picture of the pool);
// - else into memory as I420 (luma as it is, chroma split while copied)
//   for SdlPresenter and the CPU AVC444 combiner, as the software decoder's.
//
// The driver's calls have no time limit, and a driver in trouble may never
// return from one. A picture's whole work (parsing, decoding, the copy) is
// done on a thread of the decoder's own (urdpc-nvdec, deadline_worker.h),
// waited for up to 3 s. Not done by then: the decoder says it hangs (hung(),
// make_video_decoder's wrapper takes the next decoder), NVDEC is not used
// again in the process, the thread is left in the call (not cancelled: CUDA
// would keep the locks it holds) with what it works on.
#include "app/nvdec_decoder.h"

#include <dlfcn.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <string>
#include <vector>


// the loader's messages ("Cannot load libcuda.so.1" where there is no
// NVIDIA driver) are not ours to print
#define FFNV_LOG_FUNC(logctx, msg, ...)
#define FFNV_DEBUG_LOG_FUNC(logctx, msg, ...)
#include <ffnvcodec/dynlink_loader.h>

#include "app/deadline_worker.h"
#include "app/frame_pool.h"
#include "app/nv12.h"
#include "app/vulkan_pictures.h"
#include "codec/h264.h"

namespace urdpc {
namespace {

// the driver's functions and the GPU's primary context, once per process
struct Cuda
{
    CudaFunctions* cu = nullptr;
    CuvidFunctions* cv = nullptr;
    CUcontext ctx = nullptr;
    std::string device;
    CUuuid uuid{};  // matched against the Vulkan device's
    bool has_uuid = false;
    std::string error;
    // page-locked memory for the copies out of the GPU (twice as fast as
    // into pageable memory); not in the loader's list
    CUresult(CUDAAPI* mem_alloc_host)(void**, size_t) = nullptr;
    CUresult(CUDAAPI* mem_free_host)(void*) = nullptr;
};

std::string cu_error(const Cuda& c, CUresult r)
{
    const char* n = nullptr;
    if (c.cu && c.cu->cuGetErrorName)
        c.cu->cuGetErrorName(r, &n);
    return n ? n : "CUDA error " + std::to_string(static_cast<int>(r));
}

const Cuda& cuda()
{
    static const Cuda loaded = [] {
        Cuda c;
        if (cuda_load_functions(&c.cu, nullptr) < 0) {
            c.cu = nullptr;
            c.error = "NVDEC: no NVIDIA driver (libcuda.so.1)";
            return c;
        }
        if (cuvid_load_functions(&c.cv, nullptr) < 0) {
            c.cv = nullptr;
            c.error = "NVDEC: the NVIDIA driver has no decoder library (libnvcuvid.so.1)";
            return c;
        }
        CUresult r = c.cu->cuInit(0);
        int count = 0;
        if (r == CUDA_SUCCESS)
            r = c.cu->cuDeviceGetCount(&count);
        if (r != CUDA_SUCCESS || count < 1) {
            c.error = "NVDEC: no NVIDIA GPU (" + (r != CUDA_SUCCESS ? cu_error(c, r) : std::string("none")) + ")";
            return c;
        }
        CUdevice dev = 0;
        r = c.cu->cuDeviceGet(&dev, 0);
        char name[128] = {};
        if (r == CUDA_SUCCESS)
            c.cu->cuDeviceGetName(name, sizeof name, dev);
        if (r == CUDA_SUCCESS)
            r = c.cu->cuDevicePrimaryCtxRetain(&c.ctx, dev);  // held for the process' life
        if (r != CUDA_SUCCESS) {
            c.ctx = nullptr;
            c.error = "NVDEC: cannot use the GPU (" + cu_error(c, r) + ")";
            return c;
        }
        c.device = name;
        if (c.cu->cuDeviceGetUuid_v2)
            c.has_uuid = c.cu->cuDeviceGetUuid_v2(&c.uuid, dev) == CUDA_SUCCESS;
        else if (c.cu->cuDeviceGetUuid)
            c.has_uuid = c.cu->cuDeviceGetUuid(&c.uuid, dev) == CUDA_SUCCESS;
        if (void* lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_NOLOAD)) {  // loaded above
            c.mem_alloc_host = reinterpret_cast<decltype(c.mem_alloc_host)>(dlsym(lib, "cuMemAllocHost_v2"));
            c.mem_free_host = reinterpret_cast<decltype(c.mem_free_host)>(dlsym(lib, "cuMemFreeHost"));
            dlclose(lib);
        }
        return c;
    }();
    return loaded;
}

// a decoder's thread found the driver hung: nothing more of NVDEC, nothing
// of it freed either (that could block as well)
std::atomic<bool> nvdec_hung{false};

// the context current on this thread while one lives
struct CtxScope
{
    const Cuda& c;
    explicit CtxScope(const Cuda& cuda) : c(cuda) { c.cu->cuCtxPushCurrent(c.ctx); }
    ~CtxScope()
    {
        CUcontext popped = nullptr;
        c.cu->cuCtxPopCurrent(&popped);
    }
};

constexpr unsigned kExternalMemoryDedicated = 0x1;  // CUDA_EXTERNAL_MEMORY_DEDICATED

// A Vulkan picture's planes as CUDA sees them: imported once, kept with the
// picture (vk::Picture::interop) while the pool reuses it.
struct CudaPlanes
{
    const Cuda* c = nullptr;
    CUexternalMemory mem[2] = {};
    CUmipmappedArray mip[2] = {};
    CUarray array[2] = {};
    ~CudaPlanes()
    {
        if (nvdec_hung)
            return;
        CtxScope ctx(*c);
        for (int i = 0; i < 2; i++) {
            if (mip[i])
                c->cu->cuMipmappedArrayDestroy(mip[i]);
            if (mem[i])
                c->cu->cuDestroyExternalMemory(mem[i]);
        }
    }
};

// whether pictures can go to the Vulkan presenter's device: it lives, it is
// this GPU, both sides share memory
const vk::Device* vulkan_target(const Cuda& c)
{
    if (!vk::gpu_pictures() || !c.has_uuid || !c.cu->cuImportExternalMemory || !c.cu->cuDestroyExternalMemory ||
        !c.cu->cuExternalMemoryGetMappedMipmappedArray || !c.cu->cuMipmappedArrayGetLevel ||
        !c.cu->cuMipmappedArrayDestroy || !c.cu->cuMemcpy2DAsync || !c.cu->cuStreamSynchronize)
        return nullptr;
    const vk::Device* d = vk::device_if_made();
    if (!d || !d->external_fd || std::memcmp(d->uuid, c.uuid.bytes, VK_UUID_SIZE) != 0)
        return nullptr;
    return d;
}

std::atomic<uint64_t> next_nvdec_id{1};
std::atomic<uint64_t> next_nvdec_serial{1};

// the decoder's work, on its thread (but made and opened on the caller's)
class NvdecCore
{
public:
    NvdecCore(const Cuda& c, VideoRange range) : c_(c), range_(range), vk_(vulkan_target(c))
    {
        if (vk_)
            vk_pool_ = std::make_shared<vk::PicturePool>(*vk_, vk::Picture::Format::Nv12, true);
    }

    ~NvdecCore()
    {
        CtxScope ctx(c_);
        if (parser_)
            c_.cv->cuvidDestroyVideoParser(parser_);
        if (decoder_)
            c_.cv->cuvidDestroyDecoder(decoder_);
        if (staging_)
            c_.mem_free_host(staging_);
    }

    bool open(std::string* err)
    {
        CUVIDPARSERPARAMS p{};
        p.CodecType = cudaVideoCodec_H264;
        p.ulMaxNumDecodeSurfaces = 1;  // the sequence callback says how many
        p.ulMaxDisplayDelay = 0;       // shown as soon as decoded
        p.pUserData = this;
        p.pfnSequenceCallback = &NvdecCore::on_sequence;
        p.pfnDecodePicture = &NvdecCore::on_decode;
        p.pfnDisplayPicture = &NvdecCore::on_display;
        CtxScope ctx(c_);
        const CUresult r = c_.cv->cuvidCreateVideoParser(&parser_, &p);
        if (r != CUDA_SUCCESS) {
            parser_ = nullptr;
            *err = "NVDEC: cannot make the parser (" + cu_error(c_, r) + ")";
            return false;
        }
        return true;
    }

    std::string name() const { return "NVDEC (" + c_.device + (vk_ ? ", to Vulkan" : "") + ")"; }

    bool decode(ByteView annexb, DecodedPicture* out)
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
        CtxScope ctx(c_);
        CUVIDSOURCEDATAPACKET pkt{};
        pkt.payload = annexb.data();
        pkt.payload_size = static_cast<tcu_ulong>(annexb.size());
        pkt.flags = CUVID_PKT_ENDOFPICTURE | CUVID_PKT_TIMESTAMP;
        pkt.timestamp = static_cast<CUvideotimestamp>(++packets_);
        shown_ = -1;
        failed_ = false;
        const CUresult r = c_.cv->cuvidParseVideoData(parser_, &pkt);
        if (r != CUDA_SUCCESS || failed_)
            return false;
        if (shown_ < 0)
            return true;  // parameter sets only
        return copy_out(shown_, out);
    }

private:
    // a new sequence: the decoder made for its size (again if it changed)
    static int CUDAAPI on_sequence(void* self, CUVIDEOFORMAT* f) { return static_cast<NvdecCore*>(self)->sequence(f); }
    static int CUDAAPI on_decode(void* self, CUVIDPICPARAMS* p) { return static_cast<NvdecCore*>(self)->picture(p); }
    static int CUDAAPI on_display(void* self, CUVIDPARSERDISPINFO* d)
    {
        if (d)
            static_cast<NvdecCore*>(self)->shown_ = d->picture_index;
        return 1;
    }

    int sequence(CUVIDEOFORMAT* f)
    {
        if (f->chroma_format != cudaVideoChromaFormat_420 || f->bit_depth_luma_minus8 != 0) {
            std::fprintf(stderr, "urdpc: NVDEC: only 8-bit 4:2:0 is decoded\n");
            failed_ = true;
            return 0;
        }
        const unsigned surfaces = f->min_num_decode_surfaces + 1u;
        const auto w = static_cast<unsigned>(f->display_area.right - f->display_area.left);
        const auto h = static_cast<unsigned>(f->display_area.bottom - f->display_area.top);
        if (decoder_ && f->coded_width == coded_w_ && f->coded_height == coded_h_ && w == width_ && h == height_ &&
            surfaces <= surfaces_)
            return static_cast<int>(surfaces_);
        if (decoder_) {
            c_.cv->cuvidDestroyDecoder(decoder_);
            decoder_ = nullptr;
        }
        CUVIDDECODECREATEINFO ci{};
        ci.ulWidth = f->coded_width;
        ci.ulHeight = f->coded_height;
        ci.ulMaxWidth = f->coded_width;
        ci.ulMaxHeight = f->coded_height;
        ci.ulNumDecodeSurfaces = surfaces;
        ci.CodecType = cudaVideoCodec_H264;
        ci.ChromaFormat = cudaVideoChromaFormat_420;
        ci.ulCreationFlags = cudaVideoCreate_PreferCUVID;
        ci.display_area.left = static_cast<short>(f->display_area.left);
        ci.display_area.top = static_cast<short>(f->display_area.top);
        ci.display_area.right = static_cast<short>(f->display_area.right);
        ci.display_area.bottom = static_cast<short>(f->display_area.bottom);
        ci.OutputFormat = cudaVideoSurfaceFormat_NV12;
        ci.DeinterlaceMode = cudaVideoDeinterlaceMode_Weave;
        ci.ulTargetWidth = w;
        ci.ulTargetHeight = h;
        ci.ulNumOutputSurfaces = 1;  // mapped only while copied
        const CUresult r = c_.cv->cuvidCreateDecoder(&decoder_, &ci);
        if (r != CUDA_SUCCESS) {
            decoder_ = nullptr;
            std::fprintf(stderr, "urdpc: NVDEC: cannot decode %ux%u (%s)\n", f->coded_width, f->coded_height,
                         cu_error(c_, r).c_str());
            failed_ = true;
            return 0;
        }
        coded_w_ = f->coded_width;
        coded_h_ = f->coded_height;
        width_ = w;
        height_ = h;
        surfaces_ = surfaces;
        id_ = next_nvdec_id++;
        return static_cast<int>(surfaces);
    }

    int picture(CUVIDPICPARAMS* p)
    {
        if (!decoder_ || c_.cv->cuvidDecodePicture(decoder_, p) != CUDA_SUCCESS) {
            failed_ = true;
            return 0;
        }
        return 1;
    }

    bool copy_out(int index, DecodedPicture* out)
    {
        CUVIDPROCPARAMS pp{};
        pp.progressive_frame = 1;
        CUdeviceptr src = 0;
        unsigned pitch = 0;
        CUresult r = c_.cv->cuvidMapVideoFrame(decoder_, index, &src, &pitch, &pp);
        if (r != CUDA_SUCCESS)
            return false;
        if (vk_) {
            const bool ok = copy_to_vulkan(src, pitch, out);
            c_.cv->cuvidUnmapVideoFrame(decoder_, src);
            if (ok)
                return true;
            // the device refused (out of memory?): through memory from now on
            std::fprintf(stderr, "urdpc: NVDEC: pictures to Vulkan failed; through memory\n");
            vk_ = nullptr;
            vk_pool_.reset();
            r = c_.cv->cuvidMapVideoFrame(decoder_, index, &src, &pitch, &pp);
            if (r != CUDA_SUCCESS)
                return false;
        }
        const size_t w = width_, h = height_;
        const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        std::shared_ptr<Frame> f = pool_->take(w * h + 2 * cw * ch);
        uint8_t* y = f->data.data();
        uint8_t* u = y + w * h;
        uint8_t* v = u + cw * ch;
        uint8_t* uv = staging(2 * cw * ch);
        CUDA_MEMCPY2D m{};
        m.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        m.srcDevice = src;
        m.srcPitch = pitch;
        m.dstMemoryType = CU_MEMORYTYPE_HOST;
        m.dstHost = y;
        m.dstPitch = w;
        m.WidthInBytes = w;
        m.Height = h;
        r = c_.cu->cuMemcpy2D(&m);
        if (r == CUDA_SUCCESS) {
            // the chroma plane follows the luma's rows, rounded up to even
            m.srcDevice = src + static_cast<CUdeviceptr>(pitch) * ((h + 1) & ~size_t{1});
            m.dstHost = uv;
            m.dstPitch = 2 * cw;
            m.WidthInBytes = 2 * cw;
            m.Height = ch;
            r = c_.cu->cuMemcpy2D(&m);
        }
        c_.cv->cuvidUnmapVideoFrame(decoder_, src);
        if (r != CUDA_SUCCESS) {
            std::fprintf(stderr, "urdpc: NVDEC: cannot copy the picture (%s)\n", cu_error(c_, r).c_str());
            return false;
        }
        split_chroma(uv, u, v, cw * ch);
        const bool full = range_ == VideoRange::Auto ? tagged_full_.value_or(true) : range_ == VideoRange::Full;
        f->plane[0] = y;
        f->plane[1] = u;
        f->plane[2] = v;
        f->stride[0] = static_cast<int>(w);
        f->stride[1] = f->stride[2] = static_cast<int>(cw);
        f->serial = next_nvdec_serial++;
        out->kind = DecodedPicture::Kind::I420;
        out->width = static_cast<uint32_t>(w);
        out->height = static_cast<uint32_t>(h);
        out->surface = id_;
        out->full_range = full;
        out->bt601 = bt601_;
        out->handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(f));
        return true;
    }

    // CUDA's view of a pool picture's planes, imported the first time
    CudaPlanes* planes_of(vk::Picture& p)
    {
        if (p.interop)
            return static_cast<CudaPlanes*>(p.interop.get());
        auto cp = std::make_shared<CudaPlanes>();
        cp->c = &c_;
        for (int i = 0; i < 2; i++) {
            VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
            gi.memory = p.mem[i];
            gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
            int fd = -1;
            if (vk_->vkGetMemoryFdKHR(vk_->dev, &gi, &fd) != VK_SUCCESS)
                return nullptr;
            CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
            hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
            hd.handle.fd = fd;  // CUDA's once imported
            hd.size = p.size[i];
            hd.flags = kExternalMemoryDedicated;
            if (c_.cu->cuImportExternalMemory(&cp->mem[i], &hd) != CUDA_SUCCESS) {
                ::close(fd);
                return nullptr;
            }
            CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC md{};
            md.arrayDesc.Width = i ? (p.width + 1) / 2 : p.width;
            md.arrayDesc.Height = i ? (p.height + 1) / 2 : p.height;
            md.arrayDesc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
            md.arrayDesc.NumChannels = i ? 2 : 1;
            md.numLevels = 1;
            if (c_.cu->cuExternalMemoryGetMappedMipmappedArray(&cp->mip[i], cp->mem[i], &md) != CUDA_SUCCESS ||
                c_.cu->cuMipmappedArrayGetLevel(&cp->array[i], cp->mip[i], 0) != CUDA_SUCCESS)
                return nullptr;
        }
        p.interop = cp;
        return cp.get();
    }

    // the mapped NV12 picture copied into a Vulkan picture by the GPU
    bool copy_to_vulkan(CUdeviceptr src, unsigned pitch, DecodedPicture* out)
    {
        std::shared_ptr<vk::Picture> p = vk_pool_->take(width_, height_);
        CudaPlanes* cp = p ? planes_of(*p) : nullptr;
        if (!cp)
            return false;
        const size_t w = width_, h = height_, cw = (w + 1) / 2, ch = (h + 1) / 2;
        CUDA_MEMCPY2D m{};
        m.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        m.srcDevice = src;
        m.srcPitch = pitch;
        m.dstMemoryType = CU_MEMORYTYPE_ARRAY;
        m.dstArray = cp->array[0];
        m.WidthInBytes = w;
        m.Height = h;
        CUresult r = c_.cu->cuMemcpy2DAsync(&m, nullptr);
        if (r == CUDA_SUCCESS) {
            m.srcDevice = src + static_cast<CUdeviceptr>(pitch) * ((h + 1) & ~size_t{1});
            m.dstArray = cp->array[1];
            m.WidthInBytes = 2 * cw;
            m.Height = ch;
            r = c_.cu->cuMemcpy2DAsync(&m, nullptr);
        }
        // done before the picture is handed over (and the frame unmapped)
        if (r == CUDA_SUCCESS)
            r = c_.cu->cuStreamSynchronize(nullptr);
        if (r != CUDA_SUCCESS) {
            std::fprintf(stderr, "urdpc: NVDEC: cannot copy the picture to Vulkan (%s)\n", cu_error(c_, r).c_str());
            return false;
        }
        const bool full = range_ == VideoRange::Auto ? tagged_full_.value_or(true) : range_ == VideoRange::Full;
        *out = vk::decoded(std::move(p), static_cast<uint32_t>(w), static_cast<uint32_t>(h), id_, full, bt601_);
        return true;
    }

    // the chroma's way out of the GPU: page-locked if the driver gives it
    uint8_t* staging(size_t bytes)
    {
        if (c_.mem_alloc_host && c_.mem_free_host && staging_bytes_ < bytes) {
            if (staging_)
                c_.mem_free_host(staging_);
            staging_ = nullptr;
            staging_bytes_ = 0;
            if (c_.mem_alloc_host(&staging_, bytes) == CUDA_SUCCESS)
                staging_bytes_ = bytes;
            else
                staging_ = nullptr;
        }
        if (staging_)
            return static_cast<uint8_t*>(staging_);
        uv_.resize(bytes);
        return uv_.data();
    }

    const Cuda& c_;
    VideoRange range_;
    CUvideoparser parser_ = nullptr;
    CUvideodecoder decoder_ = nullptr;
    unsigned coded_w_ = 0, coded_h_ = 0, width_ = 0, height_ = 0, surfaces_ = 0;
    uint64_t id_ = 0;
    uint64_t packets_ = 0;
    int shown_ = -1;
    bool failed_ = false;
    std::optional<bool> tagged_full_;
    bool bt601_ = false;
    std::vector<uint8_t> uv_;  // where there is no page-locked memory
    void* staging_ = nullptr;
    size_t staging_bytes_ = 0;
    std::shared_ptr<FramePool> pool_ = std::make_shared<FramePool>();
    const vk::Device* vk_ = nullptr;  // pictures to Vulkan
    std::shared_ptr<vk::PicturePool> vk_pool_;
};

class NvdecDecoder final : public VideoDecoder
{
public:
    static constexpr auto kDeadline = std::chrono::seconds(3);

    explicit NvdecDecoder(std::shared_ptr<NvdecCore> core) : name_(core->name())
    {
        job_->core = std::move(core);
    }
    ~NvdecDecoder() override
    {
        if (hung_) {
            // maybe the thread's still, the driver's: never freed (kept where
            // LeakSanitizer sees it)
            static std::mutex mx;
            static auto* kept = new std::vector<std::shared_ptr<Job>>;
            std::lock_guard lk(mx);
            kept->push_back(job_);
        }
    }

    // the core's while it is not at work (its name loses "to Vulkan" when
    // copies there fail)
    std::string name() const override { return hung_ ? name_ : job_->core->name(); }
    bool hung() const override { return hung_; }

    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        *out = {};
        if (!hung_ && nvdec_hung) {
            std::fprintf(stderr, "urdpc: %s: another NVDEC decoder hung\n", name_.c_str());
            hung_ = true;
        }
        if (hung_)
            return false;
        // the job's own copy: the caller's bytes may be gone while it runs
        job_->in.assign(annexb.begin(), annexb.end());
        const bool done = worker_.run(
            [j = job_, hang = test_hang_] {
                if (hang)
                    for (;;)
                        std::this_thread::sleep_for(std::chrono::hours(1));
                j->ok = j->core->decode(ByteView(j->in.data(), j->in.size()), &j->out);
            },
            kDeadline);
        if (!done) {
            std::fprintf(stderr, "urdpc: %s did not finish a picture in %d s: the driver hangs, NVDEC not used again\n",
                         name_.c_str(), static_cast<int>(kDeadline.count()));
            nvdec_hung = true;
            hung_ = true;
            return false;
        }
        *out = std::move(job_->out);
        job_->out = {};
        return job_->ok;
    }

private:
    // what a picture's work uses: the thread's too
    struct Job
    {
        std::shared_ptr<NvdecCore> core;
        std::vector<uint8_t> in;
        DecodedPicture out;
        bool ok = false;
    };
    std::string name_;
    std::shared_ptr<Job> job_ = std::make_shared<Job>();
    DeadlineWorker worker_{"urdpc-nvdec", false};
    bool hung_ = false;
    // URDPC_TEST_NVDEC_HANG (tests): the first picture's work never ends, as
    // in a driver call that never returns
    bool test_hang_ = std::getenv("URDPC_TEST_NVDEC_HANG") != nullptr;
};

}  // namespace

std::unique_ptr<VideoDecoder> make_nvdec_decoder(std::string* err, VideoRange range)
{
    if (std::getenv("URDPC_NO_NVDEC")) {  // A/B
        *err = "NVDEC: off (URDPC_NO_NVDEC)";
        return nullptr;
    }
    const Cuda& c = cuda();
    if (!c.ctx) {
        *err = c.error;
        return nullptr;
    }
    if (nvdec_hung) {
        *err = "NVDEC: the driver hung before";
        return nullptr;
    }
    auto core = std::make_shared<NvdecCore>(c, range);
    if (!core->open(err))
        return nullptr;
    return std::make_unique<NvdecDecoder>(std::move(core));
}

}  // namespace urdpc
