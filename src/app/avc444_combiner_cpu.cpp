// SPDX-License-Identifier: GPL-3.0-or-later
// The AVC444 combiner on the CPU, for platforms without a GPU one: what the
// Metal kernel (avc444_combiner_apple.mm) does, per 2x2 block, on the
// software decoder's I420 pictures, into a B G R A picture from a pool.
//
// The rows go to a few threads in bands of 16 (both layouts keep a band's
// samples within its 16 rows); Y'CbCr to R'G'B' through tables in fixed
// point (present/yuv_convert.h's matrix, within one step of its rounding).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "app/avc444_combiner.h"
#if defined(_WIN32)
#include "app/d3d11_device.h"
#elif defined(__linux__)
#include "app/vulkan_pictures.h"
#endif
#include "present/yuv_convert.h"

namespace urdpc {

namespace {

// [MS-RDPEGFX] 3.3.8.3.2: the even/even sample from the average and the
// three others, where it changes the value by 30 or more
inline int reverse(int avg, int b, int c, int d)
{
    const int r = std::clamp(4 * avg - b - c - d, 0, 255);
    return std::abs(r - avg) < 30 ? avg : r;
}

// R'G'B' = Y term + Cb term + Cr term, each in 16.16 fixed point
struct Tables
{
    int y[256], cb_g[256], cb_b[256], cr_r[256], cr_g[256];
    bool bt601 = false, full = false, made = false;

    void make(bool b601, bool f)
    {
        if (made && bt601 == b601 && full == f)
            return;
        const YuvConvert c = YuvConvert::make(b601, f);
        for (int i = 0; i < 256; i++) {
            const float v = static_cast<float>(i) / 255.0f;
            auto fx = [](float x) { return static_cast<int>(std::lround(x * 255.0f * 65536.0f)); };
            y[i] = fx(c.m[0][0] * (v + c.offset[0])) + 32768;  // the rounding, once
            cb_g[i] = fx(c.m[1][1] * (v + c.offset[1]));
            cb_b[i] = fx(c.m[1][2] * (v + c.offset[1]));
            cr_r[i] = fx(c.m[2][0] * (v + c.offset[2]));
            cr_g[i] = fx(c.m[2][1] * (v + c.offset[2]));
        }
        bt601 = b601, full = f, made = true;
    }
    static uint8_t clip(int v) { return static_cast<uint8_t>(std::clamp(v >> 16, 0, 255)); }
    void pixel(int Y, int u, int v, uint8_t* out) const
    {
        const int yy = y[Y];
        out[0] = clip(yy + cb_b[u]);              // B
        out[1] = clip(yy + cb_g[u] + cr_g[v]);    // G
        out[2] = clip(yy + cr_r[v]);              // R
        out[3] = 255;
    }
};

struct Buffer
{
    std::vector<uint8_t> data;
    RgbPicture pic;
};

// runs fn(0..n-1) on the workers and the caller, returns when all are done
class Workers
{
public:
    explicit Workers(unsigned n)
    {
        for (unsigned i = 0; i < n; i++)
            threads_.emplace_back([this] { loop(); });
    }
    ~Workers()
    {
        {
            std::lock_guard lk(mx_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : threads_)
            t.join();
    }
    unsigned size() const { return static_cast<unsigned>(threads_.size()) + 1; }
    void run(unsigned n, const std::function<void(unsigned)>& fn)
    {
        {
            std::lock_guard lk(mx_);
            fn_ = &fn;
            n_ = n;
            next_ = 0;
            left_ = n;
            gen_++;
        }
        cv_.notify_all();
        work();
        std::unique_lock lk(mx_);
        done_.wait(lk, [&] { return left_ == 0; });
        fn_ = nullptr;
    }

private:
    void work()
    {
        for (;;) {
            unsigned i;
            const std::function<void(unsigned)>* fn;
            {
                std::lock_guard lk(mx_);
                if (!fn_ || next_ >= n_)
                    return;
                i = next_++;
                fn = fn_;
            }
            (*fn)(i);
            std::lock_guard lk(mx_);
            if (--left_ == 0)
                done_.notify_all();
        }
    }
    void loop()
    {
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock lk(mx_);
                cv_.wait(lk, [&] { return stop_ || gen_ != seen; });
                if (stop_)
                    return;
                seen = gen_;
            }
            work();
        }
    }

    std::vector<std::thread> threads_;
    std::mutex mx_;
    std::condition_variable cv_, done_;
    const std::function<void(unsigned)>* fn_ = nullptr;
    unsigned n_ = 0, next_ = 0, left_ = 0;
    uint64_t gen_ = 0;
    bool stop_ = false;
};

class CpuCombiner final : public Avc444Combiner
{
public:
    explicit CpuCombiner(unsigned threads) : workers_(threads ? threads - 1 : 0) {}

    size_t surfaces_kept() const override { return pool_.size(); }
    std::string name() const override { return "CPU, " + std::to_string(workers_.size()) + " thread(s)"; }

    DecodedPicture combine(const DecodedPicture& main, const DecodedPicture& aux, Avc444Version v,
                           uint32_t layout_width, const ChromaMask& mask, bool reverse_filter,
                           std::string* err) override
    {
#if defined(_WIN32)
        // the hardware decoder's views on the GPU (the D3D11 presenter's),
        // read back: the GPU combiner does without
        const DecodedPicture main_mem = d3d11::in_memory(main), aux_mem = d3d11::in_memory(aux);
        const PlanarPicture* m = main_mem.planar();
        const PlanarPicture* a = aux_mem.planar();
#elif defined(__linux__)
        // the same for the Vulkan presenter's (when the GPU combiner is off)
        const DecodedPicture main_mem = vk::in_memory(main), aux_mem = vk::in_memory(aux);
        const PlanarPicture* m = main_mem.planar();
        const PlanarPicture* a = aux_mem.planar();
#else
        const PlanarPicture* m = main.planar();
        const PlanarPicture* a = aux.planar();
#endif
        if (!m || !a) {
            *err = "views not in memory (I420)";
            return {};
        }
        const uint32_t w = main.width, h = main.height;
        if (w == 0 || h == 0 || (w & 1) || (h & 1)) {
            *err = "view size " + std::to_string(w) + "x" + std::to_string(h);
            return {};
        }
        tables_.make(main.bt601, main.full_range);
        std::shared_ptr<Buffer> buf = take(w, h);
        Job j{m, a, aux.width, aux.height, w, h, layout_width, v == Avc444Version::V2, reverse_filter, &mask, buf.get()};
        const unsigned bands = (h + 15) / 16;
        const unsigned parts = std::min(bands, workers_.size() * 2);
        const std::function<void(unsigned)> fn = [&](unsigned i) {
            const uint32_t b0 = bands * i / parts, b1 = bands * (i + 1) / parts;
            rows(j, b0 * 16, std::min(h, b1 * 16));
        };
        workers_.run(parts, fn);
        buf->pic.serial = ++serial_;
        DecodedPicture out;
        out.kind = DecodedPicture::Kind::Rgb;
        out.width = w;
        out.height = h;
        out.full_range = true;
        out.surface = main.surface ^ (uint64_t{1} << 62);  // not the main view's texture
        out.handle = std::shared_ptr<void>(buf, &buf->pic);
        return out;
    }

private:
    struct Job
    {
        const PlanarPicture *m, *a;
        uint32_t aw, ah;  // the auxiliary view's size
        uint32_t w, h;
        uint32_t layout_width;
        bool v2, filter;
        const ChromaMask* mask;
        Buffer* out;
    };

    // rows y0..y1 (even) of the output
    void rows(const Job& j, uint32_t y0, uint32_t y1) const
    {
        const PlanarPicture &m = *j.m, &a = *j.a;
        const uint32_t cw = (j.aw + 1) / 2, ch = (j.ah + 1) / 2;
        const uint32_t hw = j.layout_width / 2, qw = j.layout_width / 4;
        const int os = j.out->pic.stride;
        uint8_t* const out = j.out->data.data();
        for (uint32_t Y = y0; Y < y1; Y += 2) {
            const uint32_t gy = Y / 2;
            const uint8_t* my0 = m.plane[0] + static_cast<size_t>(Y) * m.stride[0];
            const uint8_t* my1 = my0 + m.stride[0];
            const uint8_t* mu = m.plane[1] + static_cast<size_t>(gy) * m.stride[1];
            const uint8_t* mv = m.plane[2] + static_cast<size_t>(gy) * m.stride[2];
            uint8_t* o0 = out + static_cast<size_t>(Y) * os;
            uint8_t* o1 = o0 + os;
            const uint32_t myb = Y / 16;
            // the auxiliary rows this pair of rows reads
            const uint8_t *ay_u = nullptr, *ay_v = nullptr, *ay0 = nullptr, *ay1 = nullptr, *acu = nullptr,
                          *acv = nullptr;
            bool row_ok;
            if (!j.v2) {
                const uint32_t ru = 16 * (gy / 8) + gy % 8, rv = ru + 8;
                row_ok = gy < ch && rv < j.ah;
                if (row_ok) {
                    ay_u = a.plane[0] + static_cast<size_t>(ru) * a.stride[0];
                    ay_v = a.plane[0] + static_cast<size_t>(rv) * a.stride[0];
                    acu = a.plane[1] + static_cast<size_t>(gy) * a.stride[1];
                    acv = a.plane[2] + static_cast<size_t>(gy) * a.stride[2];
                }
            } else {
                row_ok = Y + 1 < j.ah && gy < ch;
                if (row_ok) {
                    ay0 = a.plane[0] + static_cast<size_t>(Y) * a.stride[0];
                    ay1 = ay0 + a.stride[0];
                    acu = a.plane[1] + static_cast<size_t>(gy) * a.stride[1];
                    acv = a.plane[2] + static_cast<size_t>(gy) * a.stride[2];
                }
            }
            for (uint32_t X = 0, gx = 0; X < j.w; X += 2, gx++) {
                int cu[4], cv[4];
                cu[0] = cu[1] = cu[2] = cu[3] = mu[gx];
                cv[0] = cv[1] = cv[2] = cv[3] = mv[gx];
                const uint32_t mx = X / 16;
                const bool fresh = row_ok && mx < j.mask->cols && myb < j.mask->rows &&
                                   j.mask->fresh[static_cast<size_t>(myb) * j.mask->cols + mx] != 0;
                bool ok = false;
                if (fresh) {
                    if (!j.v2) {
                        ok = gx < cw && X + 1 < j.aw;
                        if (ok) {
                            cu[1] = acu[gx], cv[1] = acv[gx];
                            cu[2] = ay_u[X], cv[2] = ay_v[X];
                            cu[3] = ay_u[X + 1], cv[3] = ay_v[X + 1];
                        }
                    } else {
                        const uint32_t q = gx / 2;
                        ok = hw + gx < j.aw && qw + q < cw;
                        if (ok) {
                            cu[1] = ay0[gx], cv[1] = ay0[hw + gx];
                            cu[3] = ay1[gx], cv[3] = ay1[hw + gx];
                            const uint8_t* pu = (gx % 2 == 0) ? acu : acv;
                            cu[2] = pu[q], cv[2] = pu[qw + q];
                        }
                    }
                    if (ok && j.filter) {
                        cu[0] = reverse(cu[0], cu[1], cu[2], cu[3]);
                        cv[0] = reverse(cv[0], cv[1], cv[2], cv[3]);
                    }
                }
                tables_.pixel(my0[X], cu[0], cv[0], o0 + 4 * X);
                if (X + 1 < j.w)
                    tables_.pixel(my0[X + 1], cu[1], cv[1], o0 + 4 * (X + 1));
                if (Y + 1 < j.h) {
                    tables_.pixel(my1[X], cu[2], cv[2], o1 + 4 * X);
                    if (X + 1 < j.w)
                        tables_.pixel(my1[X + 1], cu[3], cv[3], o1 + 4 * (X + 1));
                }
            }
        }
    }

    // a buffer nobody shows any more, or a new one
    std::shared_ptr<Buffer> take(uint32_t w, uint32_t h)
    {
        const size_t bytes = static_cast<size_t>(w) * 4 * h;
        // free ones of another size go; of this size a few stay (more came
        // back after a burst of pictures held at once)
        size_t free_here = 0;
        pool_.erase(std::remove_if(pool_.begin(), pool_.end(),
                                   [&](const std::shared_ptr<Buffer>& b) {
                                       if (b.use_count() != 1)
                                           return false;
                                       return b->data.size() != bytes || ++free_here > kKeepFree;
                                   }),
                    pool_.end());
        for (auto& b : pool_)
            if (b.use_count() == 1 && b->data.size() == bytes)
                return b;
        auto b = std::make_shared<Buffer>();
        b->data.resize(bytes);
        b->pic.data = b->data.data();
        b->pic.stride = static_cast<int>(w * 4);
        pool_.push_back(b);
        return b;
    }

    Workers workers_;
    Tables tables_;
    std::vector<std::shared_ptr<Buffer>> pool_;
    static constexpr size_t kKeepFree = 4;
    uint64_t serial_ = 0;
};

}  // namespace

std::unique_ptr<Avc444Combiner> make_cpu_avc444_combiner(unsigned threads)
{
    if (threads == 0)
        threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
    return std::make_unique<CpuCombiner>(threads);
}

}  // namespace urdpc
