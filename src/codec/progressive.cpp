// SPDX-License-Identifier: GPL-3.0-or-later
// Parts follow FreeRDP's libfreerdp/codec/progressive.c and rfx_dwt.c (Apache-2.0,
// Copyright the FreeRDP contributors).
#include "codec/progressive.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace urdpc {
namespace rfx {
namespace {

// bits, most significant first; reads past the end give zeros (and set over)
class BitReader
{
public:
    explicit BitReader(ByteView d) : d_(d) {}
    uint32_t bit()
    {
        if (pos_ >= d_.size() * 8) {
            pos_++;
            return 0;
        }
        const uint32_t b = (d_[pos_ / 8] >> (7 - pos_ % 8)) & 1;
        pos_++;
        return b;
    }
    uint32_t bits(unsigned n)
    {
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i)
            v = (v << 1) | bit();
        return v;
    }
    bool more() const { return pos_ < d_.size() * 8; }
    size_t position() const { return pos_; }

private:
    ByteView d_;
    size_t pos_ = 0;
};

class BitWriter
{
public:
    void bit(uint32_t b)
    {
        if (n_ % 8 == 0)
            out_.push_back(0);
        if (b)
            out_.back() |= static_cast<uint8_t>(0x80 >> (n_ % 8));
        n_++;
    }
    void bits(uint32_t v, unsigned n)
    {
        for (unsigned i = n; i-- > 0;)
            bit((v >> i) & 1);
    }
    Bytes take() { return std::move(out_); }

private:
    Bytes out_;
    size_t n_ = 0;
};

constexpr int kKpMax = 80;
constexpr int kLsGr = 3;
constexpr int kUpGr = 4;
constexpr int kDnGr = 6;
constexpr int kUqGr = 3;
constexpr int kDqGr = 3;

// Golomb-Rice: a unary count of 1s, a 0, then kr bits; adapts kr
uint32_t gr_read(BitReader& br, int* krp, int* kr)
{
    uint32_t vk = 0;
    while (br.more() && br.bit())
        vk++;
    const uint32_t code = (vk << *kr) | br.bits(static_cast<unsigned>(*kr));
    if (vk == 0)
        *krp = std::max(0, *krp - 2);
    else if (vk != 1)
        *krp = std::min(kKpMax, *krp + static_cast<int>(vk));
    *kr = *krp >> kLsGr;
    return code;
}

void gr_write(BitWriter& bw, uint32_t v, int* krp, int* kr)
{
    const uint32_t vk = v >> *kr;
    for (uint32_t i = 0; i < vk; ++i)
        bw.bit(1);
    bw.bit(0);
    bw.bits(v & ((1u << *kr) - 1), static_cast<unsigned>(*kr));
    if (vk == 0)
        *krp = std::max(0, *krp - 2);
    else if (vk != 1)
        *krp = std::min(kKpMax, *krp + static_cast<int>(vk));
    *kr = *krp >> kLsGr;
}

}  // namespace

bool rlgr1_decode(ByteView data, int16_t* out, size_t count)
{
    BitReader br(data);
    int k = 1, kp = 1 << kLsGr, kr = 1, krp = 1 << kLsGr;
    size_t n = 0;
    while (n < count && br.more()) {
        if (k) {
            // run length mode: each 0 is a run of 2^k zeros, a 1 ends the
            // runs, then k bits of a shorter run and a value
            uint32_t run = 0;
            bool ended = false;
            while (br.more()) {
                if (br.bit()) {
                    ended = true;
                    break;
                }
                run += 1u << k;
                kp = std::min(kKpMax, kp + kUpGr);
                k = kp >> kLsGr;
            }
            if (ended)
                run += br.bits(static_cast<unsigned>(k));
            const size_t z = std::min<size_t>(run, count - n);
            std::fill(out + n, out + n + z, int16_t{0});
            n += z;
            if (!ended || n >= count)
                break;
            const uint32_t sign = br.bit();
            const uint32_t mag = gr_read(br, &krp, &kr) + 1;
            out[n++] = static_cast<int16_t>(sign ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag));
            kp = std::max(0, kp - kDnGr);
            k = kp >> kLsGr;
        } else {
            const uint32_t mag = gr_read(br, &krp, &kr);
            if (mag == 0)
                kp = std::min(kKpMax, kp + kUqGr);
            else
                kp = std::max(0, kp - kDqGr);
            k = kp >> kLsGr;
            out[n++] = static_cast<int16_t>((mag & 1) ? -static_cast<int32_t>((mag + 1) >> 1)
                                                      : static_cast<int32_t>(mag >> 1));
        }
    }
    std::fill(out + n, out + count, int16_t{0});
    return true;
}

Bytes rlgr1_encode(const int16_t* in, size_t count)
{
    BitWriter bw;
    int k = 1, kp = 1 << kLsGr, kr = 1, krp = 1 << kLsGr;
    size_t i = 0;
    while (i < count) {
        if (k) {
            size_t z = 0;
            while (i + z < count && in[i + z] == 0)
                z++;
            while (z >= (size_t{1} << k)) {
                bw.bit(0);
                z -= size_t{1} << k;
                i += size_t{1} << k;
                kp = std::min(kKpMax, kp + kUpGr);
                k = kp >> kLsGr;
            }
            if (i + z >= count) {
                // the rest is zeros: a shorter run ends the data (the
                // decoder fills the rest)
                if (z) {
                    bw.bit(1);
                    bw.bits(static_cast<uint32_t>(z), static_cast<unsigned>(k));
                }
                break;
            }
            bw.bit(1);
            bw.bits(static_cast<uint32_t>(z), static_cast<unsigned>(k));
            i += z;
            const int32_t v = in[i++];
            bw.bit(v < 0);
            gr_write(bw, static_cast<uint32_t>(v < 0 ? -v : v) - 1, &krp, &kr);
            kp = std::max(0, kp - kDnGr);
            k = kp >> kLsGr;
        } else {
            const int32_t v = in[i++];
            const uint32_t two = v < 0 ? static_cast<uint32_t>(-2 * v - 1) : static_cast<uint32_t>(2 * v);
            gr_write(bw, two, &krp, &kr);
            if (two == 0)
                kp = std::min(kKpMax, kp + kUqGr);
            else
                kp = std::max(0, kp - kDqGr);
            k = kp >> kLsGr;
        }
    }
    return bw.take();
}

namespace {

// [MS-RDPEGFX] 3.2.8.1.2.1: one direction of the inverse lifting with
// reduce extrapolate (low and high bands of different lengths); the values
// saturate at 16 bits on the way (as FreeRDP's)
int16_t sat16(int v)
{
    return static_cast<int16_t>(std::clamp(v, -32768, 32767));
}

template <typename At>
void idwt_line(const int16_t* low, size_t low_step, const int16_t* high, size_t high_step, size_t nl, size_t nh,
               At dst)
{
    int h0 = high[0];
    int l0 = low[0];
    int x0 = sat16(l0 - h0), x2 = x0;
    size_t o = 0;
    for (size_t j = 1; j < nh; ++j) {
        const int h1 = high[j * high_step];
        l0 = low[j * low_step];
        x2 = sat16(l0 - (h0 + h1) / 2);
        dst(o++, x0);
        dst(o++, sat16((x0 + x2) / 2 + 2 * h0));
        x0 = x2;
        h0 = h1;
    }
    // the bands here: nl = nh + 1 (levels 2, 3) or nh + 2 (level 1)
    l0 = low[nh * low_step];
    if (nl == nh + 1) {
        x0 = sat16(l0 - h0);
        dst(o++, x2);
        dst(o++, sat16((x0 + x2) / 2 + 2 * h0));
        dst(o++, x0);
    } else {
        x0 = sat16(l0 - h0 / 2);
        dst(o++, x2);
        dst(o++, sat16((x0 + x2) / 2 + 2 * h0));
        dst(o++, x0);
        l0 = low[(nh + 1) * low_step];
        dst(o++, sat16((x0 + l0) / 2));
    }
}

size_t band_l(int level) { return (64u >> level) + 1; }
size_t band_h(int level) { return level == 1 ? 31 : (64u + (1u << (level - 1))) >> level; }

// one level, the bands HL, LH, HH, LL from `b` on, the result there
void idwt_extrapolate_level(int16_t* b, int16_t* tmp, int level)
{
    const size_t nl = band_l(level), nh = band_h(level), n = nl + nh;
    const int16_t* hl = b;
    const int16_t* lh = hl + nh * nl;
    const int16_t* hh = lh + nl * nh;
    const int16_t* ll = hh + nh * nh;
    int16_t* lo = tmp;           // nl rows of n
    int16_t* hi = tmp + nl * n;  // nh rows of n
    for (size_t r = 0; r < nl; ++r)
        idwt_line(ll + r * nl, 1, hl + r * nh, 1, nl, nh,
                  [&](size_t i, int v) { lo[r * n + i] = static_cast<int16_t>(v); });
    for (size_t r = 0; r < nh; ++r)
        idwt_line(lh + r * nl, 1, hh + r * nh, 1, nl, nh,
                  [&](size_t i, int v) { hi[r * n + i] = static_cast<int16_t>(v); });
    for (size_t c = 0; c < n; ++c)
        idwt_line(lo + c, n, hi + c, n, nl, nh, [&](size_t i, int v) { b[i * n + c] = static_cast<int16_t>(v); });
}

// RemoteFX's ([MS-RDPRFX] 3.1.8.1.5): equal bands, rounded halves
void idwt_rfx_level(int16_t* buffer, int16_t* idwt, int w)
{
    const int total = w * 2;
    const int16_t* hl = buffer;
    const int16_t* lh = buffer + w * w;
    const int16_t* hh = buffer + w * w * 2;
    const int16_t* ll = buffer + w * w * 3;
    int16_t* l_dst = idwt;
    int16_t* h_dst = idwt + w * w * 2;
    for (int y = 0; y < w; ++y) {
        l_dst[0] = static_cast<int16_t>(ll[0] - ((hl[0] + hl[0] + 1) >> 1));
        h_dst[0] = static_cast<int16_t>(lh[0] - ((hh[0] + hh[0] + 1) >> 1));
        for (int n = 1; n < w; ++n) {
            const int x = n << 1;
            l_dst[x] = static_cast<int16_t>(ll[n] - ((hl[n - 1] + hl[n] + 1) >> 1));
            h_dst[x] = static_cast<int16_t>(lh[n] - ((hh[n - 1] + hh[n] + 1) >> 1));
        }
        int n = 0;
        for (; n < w - 1; ++n) {
            const int x = n << 1;
            l_dst[x + 1] = static_cast<int16_t>((hl[n] << 1) + ((l_dst[x] + l_dst[x + 2]) >> 1));
            h_dst[x + 1] = static_cast<int16_t>((hh[n] << 1) + ((h_dst[x] + h_dst[x + 2]) >> 1));
        }
        const int x = n << 1;
        l_dst[x + 1] = static_cast<int16_t>((hl[n] << 1) + l_dst[x]);
        h_dst[x + 1] = static_cast<int16_t>((hh[n] << 1) + h_dst[x]);
        ll += w, hl += w, l_dst += total;
        lh += w, hh += w, h_dst += total;
    }
    for (int x = 0; x < total; ++x) {
        const int16_t* l = idwt + x;
        const int16_t* h = idwt + x + w * total;
        int16_t* dst = buffer + x;
        *dst = static_cast<int16_t>(*l - ((*h * 2 + 1) >> 1));
        for (int n = 1; n < w; ++n) {
            l += total;
            h += total;
            dst[2 * total] = static_cast<int16_t>(*l - ((*(h - total) + *h + 1) >> 1));
            dst[total] = static_cast<int16_t>((*(h - total) << 1) + ((*dst + dst[2 * total]) >> 1));
            dst += 2 * total;
        }
        dst[total] = static_cast<int16_t>((*h << 1) + ((*dst * 2) >> 1));
    }
}

}  // namespace

void idwt(int16_t* c, bool extrapolate)
{
    int16_t tmp[4096];
    if (extrapolate) {
        idwt_extrapolate_level(c + 3807, tmp, 3);
        idwt_extrapolate_level(c + 3007, tmp, 2);
        idwt_extrapolate_level(c, tmp, 1);
    } else {
        idwt_rfx_level(c + 3840, tmp, 8);
        idwt_rfx_level(c + 3072, tmp, 16);
        idwt_rfx_level(c, tmp, 32);
    }
}

void ycbcr_to_bgra(const int16_t* y, const int16_t* cb, const int16_t* cr, uint8_t* out, size_t stride)
{
    // [MS-RDPRFX] 3.1.8.1.3 in 16.16 fixed point; the samples carry 5
    // fraction bits, luma centred on 0
    constexpr int64_t kCrR = static_cast<int64_t>(1.402525f * 65536);
    constexpr int64_t kCrG = static_cast<int64_t>(0.714401f * 65536);
    constexpr int64_t kCbG = static_cast<int64_t>(0.343730f * 65536);
    constexpr int64_t kCbB = static_cast<int64_t>(1.769905f * 65536);
    auto clip = [](int64_t v) { return static_cast<uint8_t>(std::clamp<int64_t>(v, 0, 255)); };
    for (int r = 0; r < 64; ++r) {
        uint8_t* o = out + static_cast<size_t>(r) * stride;
        for (int c = 0; c < 64; ++c, o += 4) {
            const size_t i = static_cast<size_t>(r) * 64 + c;
            const int64_t yy = (static_cast<int64_t>(y[i]) + 4096) * 65536;
            const int64_t vb = cb[i], vr = cr[i];
            o[0] = clip(((yy + kCbB * vb) >> 16) >> 5);
            o[1] = clip(((yy - kCbG * vb - kCrG * vr) >> 16) >> 5);
            o[2] = clip(((yy + kCrR * vr) >> 16) >> 5);
            o[3] = 0xFF;
        }
    }
}

}  // namespace rfx

namespace {

enum : uint16_t {
    kSync = 0xCCC0,
    kFrameBegin = 0xCCC1,
    kFrameEnd = 0xCCC2,
    kContext = 0xCCC3,
    kRegion = 0xCCC4,
    kTileSimple = 0xCCC5,
    kTileFirst = 0xCCC6,
    kTileUpgrade = 0xCCC7,
};

// a component's quantization: LL3, HL3, LH3, HH3, HL2, LH2, HH2, HL1, LH1,
// HH1 ([MS-RDPEGFX] 2.2.4.2.1.5.1 RFX_COMPONENT_CODEC_QUANT, 4 bits each,
// the low nibble first; not RemoteFX's TS_RFX_CODEC_QUANT order)
using Quant = std::array<uint8_t, 10>;

Quant read_quant(Reader& r)
{
    Quant q{};
    for (int i = 0; i < 5; ++i) {
        const uint8_t b = r.u8();
        q[static_cast<size_t>(2 * i)] = b & 0x0F;
        q[static_cast<size_t>(2 * i + 1)] = b >> 4;
    }
    return q;
}

struct ProgQuant
{
    Quant y{}, cb{}, cr{};
};

// the bands in the order of the coefficients: offset, length, index in Quant
struct Band
{
    uint16_t offset, length;
    uint8_t q;
};
constexpr Band kExtrapolate[10] = {{0, 1023, 7},   {1023, 1023, 8}, {2046, 961, 9}, {3007, 272, 4}, {3279, 272, 5},
                                   {3551, 256, 6}, {3807, 72, 1},   {3879, 72, 2},  {3951, 64, 3},  {4015, 81, 0}};
constexpr Band kRfx[10] = {{0, 1024, 7},   {1024, 1024, 8}, {2048, 1024, 9}, {3072, 256, 4}, {3328, 256, 5},
                           {3584, 256, 6}, {3840, 64, 1},   {3904, 64, 2},   {3968, 64, 3},  {4032, 64, 0}};

int16_t shl(int32_t v, int s) { return static_cast<int16_t>(static_cast<uint32_t>(v) << s); }

// SRL ([MS-RDPEGFX] 3.2.8.1.2.3): the upgrade's values of coefficients
// still zero, run length coded
struct Srl
{
    rfx::BitReader* bs;
    int kp = 8;
    bool mode = false;  // unary next
    uint32_t nz = 0;

    int read(unsigned nbits)
    {
        if (nz) {
            nz--;
            return 0;
        }
        const int k = kp / 8;
        if (!mode) {
            if (!bs->bit()) {
                nz = (1u << k) - 1;
                kp = std::min(80, kp + 4);
                return 0;
            }
            mode = true;
            nz = k ? bs->bits(static_cast<unsigned>(k)) : 0;
            if (nz) {
                nz--;
                return 0;
            }
        }
        mode = false;
        const uint32_t sign = bs->bit();
        kp = kp < 6 ? 0 : kp - 6;
        if (nbits == 1)
            return sign ? -1 : 1;
        uint32_t mag = 1;
        const uint32_t max = (1u << nbits) - 1;
        while (mag < max && !bs->bit())
            mag++;
        return sign ? -static_cast<int>(mag) : static_cast<int>(mag);
    }
};

}  // namespace

namespace {

// The signs of 4096 values: two bits each. An upgrade asks of a coefficient
// only whether it was zero so far and its sign; kept as values they would
// double a tile's memory (24 KB of 48).
struct Signs
{
    uint64_t set[64];  // not zero
    uint64_t neg[64];  // below zero

    void from(const int16_t* v)
    {
        for (size_t w = 0; w < 64; ++w, v += 64) {
            uint64_t s = 0, n = 0;
            for (unsigned i = 0; i < 64; i += 4) {
                uint64_t four;
                std::memcpy(&four, v + i, sizeof four);
                if (!four)
                    continue;  // most are zero
                for (unsigned k = i; k < i + 4; ++k) {
                    s |= uint64_t{v[k] != 0} << k;
                    n |= uint64_t{v[k] < 0} << k;
                }
            }
            set[w] = s;
            neg[w] = n;
        }
    }
    bool zero(size_t i) const { return !(set[i / 64] >> (i % 64) & 1); }
    bool negative(size_t i) const { return neg[i / 64] >> (i % 64) & 1; }
    // one that was zero is v now (not zero)
    void put(size_t i, int v)
    {
        set[i / 64] |= uint64_t{1} << (i % 64);
        neg[i / 64] |= uint64_t{v < 0} << (i % 64);
    }
};

}  // namespace

struct ProgressiveDecoder::Tile
{
    int16_t current[3][4096];  // the coefficients so far, dequantized
    Signs sign[3];             // of the values as sent
    Quant bitpos[3];
    bool extrapolate = false;
    bool sent = false;  // in the current frame (Surface::sent)
};

struct ProgressiveDecoder::Surface
{
    bool subband_diff = false;
    std::map<uint32_t, std::unique_ptr<Tile>> tiles;  // y << 16 | x
    std::vector<uint32_t> sent;                       // the current frame's, each once
};

ProgressiveDecoder::ProgressiveDecoder() = default;
ProgressiveDecoder::~ProgressiveDecoder() = default;

namespace {

// the three components' coefficients (changed on the way) as a picture at
// (x, y), inside `rects`
void draw_tile(int16_t (&px)[3][4096], bool extrapolate, uint32_t x, uint32_t y, const std::vector<GfxRect>& rects,
               Image* im, Canvas* canvas)
{
    for (auto& c : px)
        rfx::idwt(c, extrapolate);
    rfx::ycbcr_to_bgra(px[0], px[1], px[2], im->px.data(), 64 * 4);
    canvas->put(*im, x, y, &rects);
}

}  // namespace

void ProgressiveDecoder::end_frame()
{
    for (auto& [id, s] : surfaces_) {
        for (uint32_t at : s->sent)
            if (auto t = s->tiles.find(at); t != s->tiles.end() && t->second)
                t->second->sent = false;
        s->sent.clear();
    }
}

void ProgressiveDecoder::drop(uint16_t surface)
{
    surfaces_.erase(surface);
}

void ProgressiveDecoder::clear()
{
    surfaces_.clear();
}

size_t ProgressiveDecoder::bytes() const
{
    size_t n = 0;
    for (const auto& [id, s] : surfaces_)
        n += s->tiles.size() * sizeof(Tile);
    return n;
}

bool ProgressiveDecoder::decode(uint16_t surface_id, ByteView data, Canvas* canvas, std::string* err,
                                std::vector<GfxRect>* drawn)
{
    auto bad = [&](const std::string& why) {
        *err = "progressive: " + why;
        return false;
    };
    std::unique_ptr<Surface>& sp = surfaces_[surface_id];
    if (!sp)
        sp = std::make_unique<Surface>();
    Surface& s = *sp;
    Reader r(data);
    while (!r.empty()) {
        const uint16_t type = r.u16le();
        const uint32_t len = r.u32le();
        if (!r.ok() || len < 6)
            return bad("short block");
        Reader b(r.bytes(len - 6));
        if (!r.ok())
            return bad("block beyond the data");
        switch (type) {
        case kSync:
            if (b.u32le() != 0xCACCACCA || b.u16le() != 0x0100 || !b.ok())
                return bad("bad sync");
            break;
        case kFrameBegin:
        case kFrameEnd:
            break;
        case kContext: {
            b.u8();  // context id
            const uint16_t tile_size = b.u16le();
            const uint8_t flags = b.u8();
            if (!b.ok() || tile_size != 64)
                return bad("bad context");
            s.subband_diff = (flags & 0x01) != 0;
            break;
        }
        case kRegion: {
            const uint8_t tile_size = b.u8();
            const uint16_t num_rects = b.u16le();
            const uint8_t num_quant = b.u8();
            const uint8_t num_prog = b.u8();
            const uint8_t flags = b.u8();
            const uint16_t num_tiles = b.u16le();
            const uint32_t tile_bytes = b.u32le();
            if (!b.ok() || tile_size != 64)
                return bad("bad region");
            const bool extrapolate = (flags & 0x01) != 0;
            std::vector<GfxRect> rects(num_rects);
            for (GfxRect& rc : rects) {
                const uint32_t x = b.u16le(), y = b.u16le(), w = b.u16le(), h = b.u16le();
                rc = {static_cast<uint16_t>(std::min<uint32_t>(x, 0xFFFF)),
                      static_cast<uint16_t>(std::min<uint32_t>(y, 0xFFFF)),
                      static_cast<uint16_t>(std::min<uint32_t>(x + w, 0xFFFF)),
                      static_cast<uint16_t>(std::min<uint32_t>(y + h, 0xFFFF))};
            }
            if (drawn)  // tiles are drawn clipped to them (an upper bound, also when a tile fails)
                drawn->insert(drawn->end(), rects.begin(), rects.end());
            std::vector<Quant> quants(num_quant);
            for (Quant& q : quants)
                q = read_quant(b);
            std::vector<ProgQuant> progs(num_prog);
            for (ProgQuant& p : progs) {
                b.u8();  // quality
                p.y = read_quant(b);
                p.cb = read_quant(b);
                p.cr = read_quant(b);
            }
            Reader tr(b.bytes(tile_bytes));
            if (!b.ok())
                return bad("region beyond its block");
            const Band* bands = extrapolate ? kExtrapolate : kRfx;
            Image tile_px(64, 64);
            // what the frame's earlier tiles show in these rectangles: a
            // tile is sent once, each region draws its own part of it
            for (uint32_t at : s.sent) {
                const uint32_t x = (at & 0xFFFF) * 64, y = (at >> 16) * 64;
                if (std::none_of(rects.begin(), rects.end(), [&](const GfxRect& rc) {
                        return rc.left < x + 64 && rc.right > x && rc.top < y + 64 && rc.bottom > y;
                    }))
                    continue;
                const Tile& tl = *s.tiles[at];
                int16_t px[3][4096];
                std::memcpy(px, tl.current, sizeof px);
                draw_tile(px, tl.extrapolate, x, y, rects, &tile_px, canvas);
            }
            for (uint16_t t = 0; t < num_tiles; ++t) {
                const uint16_t ttype = tr.u16le();
                const uint32_t tlen = tr.u32le();
                if (!tr.ok() || tlen < 6)
                    return bad("short tile");
                Reader tb(tr.bytes(tlen - 6));
                if (!tr.ok())
                    return bad("tile beyond its region");
                uint8_t qi[3];
                for (uint8_t& q : qi)
                    q = tb.u8();
                const uint16_t xi = tb.u16le(), yi = tb.u16le();
                uint8_t tflags = 0, quality = 0xFF;
                if (ttype != kTileUpgrade)
                    tflags = tb.u8();
                if (ttype != kTileSimple)
                    quality = tb.u8();
                if (!tb.ok() || (ttype != kTileSimple && ttype != kTileFirst && ttype != kTileUpgrade))
                    return bad("bad tile");
                if (qi[0] >= num_quant || qi[1] >= num_quant || qi[2] >= num_quant ||
                    (quality != 0xFF && quality >= num_prog))
                    return bad("tile quantizer out of range");
                if (static_cast<uint32_t>(xi) * 64 >= canvas->width() || static_cast<uint32_t>(yi) * 64 >= canvas->height())
                    return bad("tile beyond the surface");
                const ProgQuant pq = quality == 0xFF ? ProgQuant{} : progs[quality];
                const Quant* pqs[3] = {&pq.y, &pq.cb, &pq.cr};
                std::unique_ptr<Tile>& tp = s.tiles[static_cast<uint32_t>(yi) << 16 | xi];
                int16_t px[3][4096];
                if (ttype != kTileUpgrade) {
                    const uint16_t lens[4] = {tb.u16le(), tb.u16le(), tb.u16le(), tb.u16le()};
                    const ByteView comp[3] = {tb.bytes(lens[0]), tb.bytes(lens[1]), tb.bytes(lens[2])};
                    tb.bytes(lens[3]);  // tail
                    if (!tb.ok())
                        return bad("tile data beyond the tile");
                    const bool diff = (tflags & 0x01) != 0;
                    if (!tp) {
                        tp = std::make_unique<Tile>();
                        std::memset(tp->current, 0, sizeof tp->current);
                    }
                    for (int c = 0; c < 3; ++c) {
                        int16_t* v = px[c];
                        rfx::rlgr1_decode(comp[c], v, 4096);
                        tp->sign[c].from(v);
                        const Band& ll = bands[9];
                        for (int i = 1; i < ll.length; ++i)  // LL3: differences
                            v[ll.offset + i] = static_cast<int16_t>(v[ll.offset + i] + v[ll.offset + i - 1]);
                        const Quant& q = quants[qi[c]];
                        for (int k = 0; k < 10; ++k) {
                            const int bp = q[bands[k].q] + (*pqs[c])[bands[k].q];
                            tp->bitpos[c][bands[k].q] = static_cast<uint8_t>(bp);
                            const int sh = std::max(0, bp - 1);
                            for (int i = 0; i < bands[k].length; ++i)
                                v[bands[k].offset + i] = shl(v[bands[k].offset + i], sh);
                        }
                        if (diff)
                            for (int i = 0; i < 4096; ++i)
                                v[i] = static_cast<int16_t>(v[i] + tp->current[c][i]);
                        std::memcpy(tp->current[c], v, sizeof tp->current[c]);
                    }
                } else {
                    uint16_t lens[6];
                    for (uint16_t& l : lens)
                        l = tb.u16le();
                    ByteView srl[3], raw[3];
                    for (int c = 0; c < 3; ++c) {
                        srl[c] = tb.bytes(lens[2 * c]);
                        raw[c] = tb.bytes(lens[2 * c + 1]);
                    }
                    if (!tb.ok())
                        return bad("upgrade data beyond the tile");
                    if (!tp)
                        return bad("upgrade of a tile never sent");
                    for (int c = 0; c < 3; ++c) {
                        rfx::BitReader sb(srl[c]), rb(raw[c]);
                        Srl state{&sb};
                        const Quant& q = quants[qi[c]];
                        for (int k = 0; k < 10; ++k) {
                            const Band& band = bands[k];
                            const int bp = q[band.q] + (*pqs[c])[band.q];
                            const int nbits = tp->bitpos[c][band.q] - bp;
                            if (nbits < 0)
                                return bad("upgrade to a coarser quality");
                            tp->bitpos[c][band.q] = static_cast<uint8_t>(bp);
                            if (nbits == 0)
                                continue;
                            const int sh = std::max(0, bp - 1);
                            int16_t* cur = tp->current[c] + band.offset;
                            Signs& sg = tp->sign[c];
                            for (int i = 0; i < band.length; ++i) {
                                const size_t at = static_cast<size_t>(band.offset + i);
                                int in;
                                if (k == 9) {  // LL3: raw bits, no sign
                                    in = static_cast<int>(rb.bits(static_cast<unsigned>(nbits)));
                                } else if (!sg.zero(at)) {
                                    in = static_cast<int>(rb.bits(static_cast<unsigned>(nbits)));
                                    if (sg.negative(at))
                                        in = -in;
                                } else {
                                    in = state.read(static_cast<unsigned>(nbits));
                                    if (in)
                                        sg.put(at, in);
                                }
                                cur[i] = static_cast<int16_t>(cur[i] + shl(in, sh));
                            }
                        }
                        if ((rb.position() + 7) / 8 > raw[c].size() || (sb.position() + 7) / 8 > srl[c].size())
                            return bad("upgrade bits beyond their data");
                        std::memcpy(px[c], tp->current[c], sizeof px[c]);
                    }
                }
                tp->extrapolate = extrapolate;
                if (!tp->sent) {
                    tp->sent = true;
                    s.sent.push_back(static_cast<uint32_t>(yi) << 16 | xi);
                }
                draw_tile(px, extrapolate, static_cast<uint32_t>(xi) * 64, static_cast<uint32_t>(yi) * 64, rects,
                          &tile_px, canvas);
            }
            if (!tr.empty())
                return bad("data after the region's tiles");
            break;
        }
        default:
            return bad("unknown block " + std::to_string(type));
        }
    }
    return true;
}

}  // namespace urdpc
