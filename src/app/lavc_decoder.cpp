// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/lavc_decoder.h"
#include "app/utf8_env.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "app/frame_pool.h"
#include "app/sw_surfaces.h"
#include "codec/h264.h"
#include "lavc/lavc_shim.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace urdpc {

namespace {

// The library's functions, loaded once for the process (never unloaded:
// pictures may outlive every decoder).
struct Lib
{
    decltype(&urdpc_lavc_abi) abi = nullptr;
    decltype(&urdpc_lavc_version) version = nullptr;
    decltype(&urdpc_lavc_open) open = nullptr;
    decltype(&urdpc_lavc_decode) decode = nullptr;
    decltype(&urdpc_lavc_flush) flush = nullptr;
    decltype(&urdpc_lavc_release) release = nullptr;
    decltype(&urdpc_lavc_close) close = nullptr;
    std::string path;
    std::string err;
};

#if defined(_WIN32)
constexpr const char* kLibName = "urdpc-lavc.dll";
#elif defined(__APPLE__)
constexpr const char* kLibName = "liburdpc-lavc.dylib";
#else
constexpr const char* kLibName = "liburdpc-lavc.so";
#endif

// the directory the executable is in, with a separator at the end
std::string exe_dir()
{
    std::string p;
#if defined(_WIN32)
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    if (n > 0 && n < MAX_PATH * 2)
        p = narrow(std::wstring(buf, n));
    const size_t cut = p.find_last_of("\\/");
#else
#if defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof buf;
    if (_NSGetExecutablePath(buf, &size) == 0)
        p = buf;
#else
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0)
        p.assign(buf, static_cast<size_t>(n));
#endif
    const size_t cut = p.rfind('/');
#endif
    return cut == std::string::npos ? std::string() : p.substr(0, cut + 1);
}

void* open_lib(const std::string& path)
{
#if defined(_WIN32)
    return LoadLibraryW(widen(path).c_str());
#else
    return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}

void* sym(void* h, const char* name)
{
#if defined(_WIN32)
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(h), name));
#else
    return dlsym(h, name);
#endif
}

const Lib& lib()
{
    static const Lib l = [] {
        Lib r;
        std::vector<std::string> paths;
        if (const auto p = env_utf8("URDPC_LAVC_LIB"))
            paths.push_back(*p);
        else {
            const std::string dir = exe_dir();
            paths.push_back(dir + kLibName);
#if defined(__APPLE__)
            paths.push_back(dir + "../Frameworks/" + kLibName);
#endif
        }
        void* h = nullptr;
        for (const auto& p : paths) {
            if ((h = open_lib(p)) != nullptr) {
                r.path = p;
                break;
            }
        }
        if (!h) {
            r.err = std::string("libavcodec: no ") + kLibName + " next to the executable";
            return r;
        }
#define URDPC_LAVC_SYM(field, name) r.field = reinterpret_cast<decltype(r.field)>(sym(h, #name))
        URDPC_LAVC_SYM(abi, urdpc_lavc_abi);
        URDPC_LAVC_SYM(version, urdpc_lavc_version);
        URDPC_LAVC_SYM(open, urdpc_lavc_open);
        URDPC_LAVC_SYM(decode, urdpc_lavc_decode);
        URDPC_LAVC_SYM(flush, urdpc_lavc_flush);
        URDPC_LAVC_SYM(release, urdpc_lavc_release);
        URDPC_LAVC_SYM(close, urdpc_lavc_close);
#undef URDPC_LAVC_SYM
        if (!r.abi || !r.version || !r.open || !r.decode || !r.flush || !r.release || !r.close) {
            r.err = "libavcodec: " + r.path + " lacks the decoder's functions";
            r.open = nullptr;
        } else if (r.abi() != URDPC_LAVC_ABI) {
            r.err = "libavcodec: " + r.path + " is of another interface version";
            r.open = nullptr;
        }
        return r;
    }();
    return l;
}

int thread_count()
{
    if (const char* t = std::getenv("URDPC_LAVC_THREADS"))
        return std::clamp(std::atoi(t), 1, 64);
    return static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
}

std::atomic<uint64_t> next_serial{1};
std::atomic<uint64_t> next_decoder_id{1};

// A picture in libavcodec's memory, given back when the last holder lets go.
struct LavcPicture : PlanarPicture
{
    UrdpcLavcPicture pic{};
    ~LavcPicture() { lib().release(&pic); }
};

class LavcDecoder final : public VideoDecoder
{
public:
    LavcDecoder(UrdpcLavc* d, int threads, VideoRange range)
        : d_(d), threads_(threads), range_(range), zero_copy_(software_zero_copy()),
          surfaces_(software_surfaces() && sw_surfaces::available())
    {
        if (surfaces_)
            alloc_ = sw_surfaces::make_allocator();
    }
    ~LavcDecoder() override
    {
        lib().close(d_);
        if (alloc_)
            sw_surfaces::destroy(alloc_);
    }

    std::string name() const override
    {
        return "FFmpeg (software, " + std::to_string(threads_) + (threads_ == 1 ? " thread)" : " slice threads)");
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
                // another stream: libavcodec only ever raises how many
                // pictures it holds back (has_b_frames), so one with B
                // pictures would delay every later one; a new context
                if (!sps_.empty() && !std::equal(sps_.begin(), sps_.end(), unit.begin(), unit.end()) && !reopen())
                    return false;
                sps_.assign(unit.begin(), unit.end());
            }
        }
        auto p = std::make_shared<LavcPicture>();
        const int r = lib().decode(d_, annexb.data(), annexb.size(), &p->pic);
        if (r < 0)
            return false;
        if (r == 0)
            return true;  // parameter sets only, or held back
        const bool full = range_ == VideoRange::Auto ? tagged_full_.value_or(true) : range_ == VideoRange::Full;
        out->kind = DecodedPicture::Kind::I420;
        out->width = static_cast<uint32_t>(p->pic.width);
        out->height = static_cast<uint32_t>(p->pic.height);
        out->surface = id_;
        out->full_range = full;
        out->bt601 = bt601_;
        if (surfaces_) {
            sw_surfaces::set_full_range(alloc_, full);
            uint64_t id = 0;
            void* pb = sw_surfaces::copy(alloc_, p->pic.plane, p->pic.stride, out->width, out->height, full,
                                         bt601_, &id);
            if (!pb)
                return false;
            out->kind = DecodedPicture::Kind::CVPixelBuffer;
            out->tags = DecodedPicture::Tags::Clean;  // sw_surfaces tags the matrix (and the siting) alone
            out->surface = id;
            out->handle = std::shared_ptr<void>(pb, sw_surfaces::release);
            return true;
        }
        if (zero_copy_) {
            for (int i = 0; i < 3; i++) {
                p->plane[i] = p->pic.plane[i];
                p->stride[i] = p->pic.stride[i];
            }
            p->serial = next_serial++;
            out->handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(p));
            return true;
        }
        // --no-sw-zero-copy: a copy in memory of our own
        const size_t w = out->width, h = out->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
        std::shared_ptr<Frame> f = pool_->take(w * h + 2 * cw * ch);
        uint8_t* dst[3] = {f->data.data(), f->data.data() + w * h, f->data.data() + w * h + cw * ch};
        const size_t dw[3] = {w, cw, cw}, dh[3] = {h, ch, ch};
        for (int i = 0; i < 3; i++) {
            for (size_t row = 0; row < dh[i]; row++)
                std::memcpy(dst[i] + row * dw[i], p->pic.plane[i] + row * static_cast<size_t>(p->pic.stride[i]), dw[i]);
            f->plane[i] = dst[i];
            f->stride[i] = static_cast<int>(dw[i]);
        }
        f->serial = next_serial++;
        out->handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(f));
        return true;
    }

private:
    bool reopen()
    {
        char why[256] = {};
        UrdpcLavc* d = lib().open(threads_, why, sizeof why);
        if (!d)
            return false;
        lib().close(d_);
        d_ = d;
        return true;
    }

    UrdpcLavc* d_;
    std::vector<uint8_t> sps_;  // the stream's, as last sent
    const int threads_;
    const VideoRange range_;
    const bool zero_copy_;
    const bool surfaces_;
    sw_surfaces::Allocator* alloc_ = nullptr;
    std::optional<bool> tagged_full_;
    bool bt601_ = false;
    const uint64_t id_ = next_decoder_id++ | (uint64_t{1} << 62);
    std::shared_ptr<FramePool> pool_ = std::make_shared<FramePool>();
};

}  // namespace

std::unique_ptr<VideoDecoder> make_lavc_decoder(std::string* err, VideoRange range)
{
    if (std::getenv("URDPC_NO_LAVC")) {  // A/B
        *err = "libavcodec: off (URDPC_NO_LAVC)";
        return nullptr;
    }
    const Lib& l = lib();
    if (!l.open) {
        *err = l.err;
        return nullptr;
    }
    const int threads = thread_count();
    char why[256] = {};
    UrdpcLavc* d = l.open(threads, why, sizeof why);
    if (!d) {
        *err = why[0] ? why : "libavcodec: cannot open the decoder";
        return nullptr;
    }
    return std::make_unique<LavcDecoder>(d, threads, range);
}

}  // namespace urdpc
