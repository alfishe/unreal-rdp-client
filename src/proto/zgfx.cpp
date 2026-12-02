// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/zgfx.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace urdpc {
namespace {

enum : uint8_t {
    kComprTypeRdp8 = 0x04,
    kPacketCompressed = 0x20,
    kSegmentedSingle = 0xE0,
    kSegmentedMultipart = 0xE1,
};

struct Token
{
    uint8_t prefix_len;
    uint16_t prefix;
    uint8_t value_bits;
    bool match;          // false: literal
    uint32_t value_base; // literal byte, or the smallest distance of the range
};

// [MS-RDPEGFX] 2.2.5.3, ordered by prefix length.
constexpr std::array<Token, 40> kTokens = {{
    {1, 0, 8, false, 0},
    {5, 17, 5, true, 0},
    {5, 18, 7, true, 32},
    {5, 19, 9, true, 160},
    {5, 20, 10, true, 672},
    {5, 21, 12, true, 1696},
    {5, 24, 0, false, 0x00},
    {5, 25, 0, false, 0x01},
    {6, 44, 14, true, 5792},
    {6, 45, 15, true, 22176},
    {6, 52, 0, false, 0x02},
    {6, 53, 0, false, 0x03},
    {6, 54, 0, false, 0xFF},
    {7, 92, 18, true, 54944},
    {7, 93, 20, true, 317088},
    {7, 110, 0, false, 0x04},
    {7, 111, 0, false, 0x05},
    {7, 112, 0, false, 0x06},
    {7, 113, 0, false, 0x07},
    {7, 114, 0, false, 0x08},
    {7, 115, 0, false, 0x09},
    {7, 116, 0, false, 0x0A},
    {7, 117, 0, false, 0x0B},
    {7, 118, 0, false, 0x3A},
    {7, 119, 0, false, 0x3B},
    {7, 120, 0, false, 0x3C},
    {7, 121, 0, false, 0x3D},
    {7, 122, 0, false, 0x3E},
    {7, 123, 0, false, 0x3F},
    {7, 124, 0, false, 0x40},
    {7, 125, 0, false, 0x80},
    {8, 188, 20, true, 1365664},
    {8, 189, 21, true, 2414240},
    {8, 252, 0, false, 0x0C},
    {8, 253, 0, false, 0x38},
    {8, 254, 0, false, 0x39},
    {8, 255, 0, false, 0x66},
    {9, 380, 22, true, 4511392},
    {9, 381, 23, true, 8705696},
    {9, 382, 24, true, 17094304},
}};

class BitReader
{
public:
    BitReader(const uint8_t* p, size_t total_bits) : p_(p), total_(total_bits) {}
    bool get(unsigned n, uint32_t* v)
    {
        if (n > total_ - pos_)
            return false;
        uint32_t r = 0;
        for (unsigned i = 0; i < n; i++, pos_++)
            r = r << 1 | ((p_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1);
        *v = r;
        return true;
    }
    size_t left() const { return total_ - pos_; }
    // Skips to the next byte boundary and returns a pointer to n raw bytes.
    const uint8_t* raw(size_t n)
    {
        const size_t aligned = (pos_ + 7) & ~size_t{7};
        if (aligned > total_ || n * 8 > total_ - aligned)
            return nullptr;
        pos_ = aligned + n * 8;
        return p_ + aligned / 8;
    }

private:
    const uint8_t* p_;
    size_t total_;
    size_t pos_ = 0;
};

class BitWriter
{
public:
    void put(uint32_t v, unsigned n)
    {
        for (int i = static_cast<int>(n) - 1; i >= 0; i--) {
            acc_ = static_cast<uint8_t>(acc_ << 1 | ((v >> i) & 1));
            if (++nbits_ == 8) {
                out_.push_back(acc_);
                acc_ = 0;
                nbits_ = 0;
            }
        }
    }
    void align()
    {
        if (nbits_)
            put(0, 8 - nbits_);
    }
    void raw(ByteView b) { out_.insert(out_.end(), b.begin(), b.end()); }  // aligned only
    Bytes finish()
    {
        const uint8_t pad = static_cast<uint8_t>(nbits_ ? 8 - nbits_ : 0);
        align();
        out_.push_back(pad);
        return std::move(out_);
    }

private:
    Bytes out_;
    uint8_t acc_ = 0;
    unsigned nbits_ = 0;
};

}  // namespace

ZgfxDecoder::ZgfxDecoder(size_t max_output) : hist_(new uint8_t[kHistorySize]), max_out_(max_output) {}

void ZgfxDecoder::put(uint8_t b)
{
    hist_[idx_] = b;
    idx_ = idx_ + 1 == kHistorySize ? 0 : idx_ + 1;
    if (filled_ < kHistorySize)
        filled_++;
}

void ZgfxDecoder::put(const uint8_t* p, size_t n)
{
    if (n >= kHistorySize) {  // only the last kHistorySize bytes stay
        p += n - kHistorySize;
        n = kHistorySize;
    }
    filled_ = std::min(kHistorySize, filled_ + n);
    while (n > 0) {
        const size_t k = std::min(n, kHistorySize - idx_);
        std::memcpy(hist_.get() + idx_, p, k);
        idx_ = idx_ + k == kHistorySize ? 0 : idx_ + k;
        p += k;
        n -= k;
    }
}

bool ZgfxDecoder::segment(ByteView seg, Bytes* out)
{
    if (seg.empty())
        return false;
    const uint8_t hdr = seg[0];
    if ((hdr & 0x0F) != kComprTypeRdp8)
        return false;
    const ByteView data = seg.subspan(1);
    if (!(hdr & kPacketCompressed)) {
        if (out->size() + data.size() > max_out_)
            return false;
        put(data.data(), data.size());
        out->insert(out->end(), data.begin(), data.end());
        return true;
    }
    if (data.empty())
        return false;
    const uint8_t pad = data.back();
    const size_t body = data.size() - 1;
    if (pad > 7 || body * 8 < pad)
        return false;
    BitReader br(data.data(), body * 8 - pad);
    while (br.left() > 0) {
        // match the prefix, extending one bit at a time
        uint32_t prefix = 0;
        unsigned plen = 0;
        const Token* tok = nullptr;
        for (const Token& t : kTokens) {
            while (plen < t.prefix_len) {
                uint32_t bit = 0;
                if (!br.get(1, &bit))
                    return false;
                prefix = prefix << 1 | bit;
                plen++;
            }
            if (prefix == t.prefix) {
                tok = &t;
                break;
            }
        }
        if (!tok)
            return false;
        uint32_t v = 0;
        if (tok->value_bits && !br.get(tok->value_bits, &v))
            return false;
        if (!tok->match) {
            const uint8_t b = static_cast<uint8_t>(tok->value_bits ? v : tok->value_base);
            if (out->size() >= max_out_)
                return false;
            put(b);
            out->push_back(b);
            continue;
        }
        const uint32_t distance = tok->value_base + v;
        if (distance == 0) {  // unencoded run: a 15-bit count, then byte-aligned raw bytes
            uint32_t count = 0;
            if (!br.get(15, &count))
                return false;
            const uint8_t* p = br.raw(count);
            if (!p || out->size() + count > max_out_)
                return false;
            put(p, count);
            out->insert(out->end(), p, p + count);
            continue;
        }
        uint32_t bit = 0;
        if (!br.get(1, &bit))
            return false;
        uint32_t count = 3;
        if (bit) {
            count = 4;
            unsigned extra = 2;
            for (;;) {
                if (!br.get(1, &bit))
                    return false;
                if (!bit)
                    break;
                if (++extra > 16)  // lengths beyond 2^17 cannot fit any output
                    return false;
                count *= 2;
            }
            uint32_t add = 0;
            if (!br.get(extra, &add))
                return false;
            count += add;
        }
        if (distance > filled_ || out->size() + count > max_out_)
            return false;
        size_t src = (idx_ + kHistorySize - distance) % kHistorySize;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t b = hist_[src];
            src = src + 1 == kHistorySize ? 0 : src + 1;
            put(b);
            out->push_back(b);
        }
    }
    return true;
}

bool ZgfxDecoder::decompress(ByteView msg, Bytes* out)
{
    out->clear();
    Reader r(msg);
    const uint8_t desc = r.u8();
    if (!r.ok())
        return false;
    if (desc == kSegmentedSingle)
        return segment(r.rest(), out);
    if (desc != kSegmentedMultipart)
        return false;
    const uint16_t count = r.u16le();
    const uint32_t size = r.u32le();
    if (!r.ok() || size > max_out_)
        return false;
    out->reserve(size);
    for (uint16_t i = 0; i < count; i++) {
        const uint32_t n = r.u32le();
        const ByteView seg = r.bytes(n);
        if (!r.ok() || !segment(seg, out))
            return false;
    }
    return r.empty() && out->size() == size;
}

// ---- encoder ----

namespace {

uint32_t hash3(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 16 | static_cast<uint32_t>(p[1]) << 8 | p[2]) * 2654435761u;
}

void put_literal(BitWriter& bw, uint8_t b)
{
    for (const Token& t : kTokens)
        if (!t.match && t.value_bits == 0 && t.value_base == b) {
            bw.put(t.prefix, t.prefix_len);
            return;
        }
    bw.put(0, 1);
    bw.put(b, 8);
}

void put_match(BitWriter& bw, uint32_t distance, uint32_t length)
{
    for (const Token& t : kTokens) {
        if (!t.match || distance < t.value_base || distance - t.value_base >= (1u << t.value_bits))
            continue;
        bw.put(t.prefix, t.prefix_len);
        bw.put(distance - t.value_base, t.value_bits);
        break;
    }
    if (length == 3) {
        bw.put(0, 1);
        return;
    }
    uint32_t count = 4;
    unsigned extra = 2;
    while (length >= count * 2) {
        count *= 2;
        extra++;
    }
    bw.put(1, 1);
    for (unsigned i = 2; i < extra; i++)
        bw.put(1, 1);
    bw.put(0, 1);
    bw.put(length - count, extra);
}

constexpr size_t kMaxSegment = 65535;
constexpr uint32_t kMaxMatch = 65535;

}  // namespace

constexpr int kHashBits = 16;
constexpr int kChainDepth = 32;

void ZgfxEncoder::insert(size_t i)
{
    if (i + 3 > window_.size())
        return;
    const uint32_t h = hash3(window_.data() + i) & ((1u << kHashBits) - 1);
    prev_[i] = head_[h];
    head_[h] = base_ + i + 1;
}

Bytes ZgfxEncoder::segment(ByteView data)
{
    Bytes out;
    if (!compress_) {  // the encoder never compresses: no history to keep
        out.push_back(kComprTypeRdp8);
        out.insert(out.end(), data.begin(), data.end());
        return out;
    }
    const size_t start = window_.size();
    window_.insert(window_.end(), data.begin(), data.end());
    prev_.resize(window_.size(), 0);
    {
        if (head_.empty())
            head_.assign(size_t{1} << kHashBits, 0);
        // positions just before this segment can now complete their hash
        for (size_t i = start >= 2 ? start - 2 : 0; i < start; i++)
            insert(i);
        BitWriter bw;
        const uint8_t* w = window_.data();
        const size_t end = window_.size();
        auto match_len = [&](size_t j, size_t i) {
            uint32_t len = 0;
            while (i + len < end && len < kMaxMatch && w[j + len] == w[i + len])
                len++;
            return len;
        };
        size_t i = start;
        while (i < end) {
            // shorter than 3 is never worth a match: start the bar there, so a
            // 2-byte candidate cannot shadow a 3-byte one further back
            uint32_t best_len = 2;
            uint32_t best_dist = UINT32_MAX;
            if (i + 3 <= end) {
                if (last_dist_ && last_dist_ <= i) {
                    const uint32_t len = match_len(i - last_dist_, i);
                    if (len > best_len) {
                        best_len = len;
                        best_dist = last_dist_;
                    }
                }
                const uint32_t h = hash3(w + i) & ((1u << kHashBits) - 1);
                uint64_t cand = head_[h];
                for (int depth = 0; cand > base_ && depth < kChainDepth && best_len < kMaxMatch; depth++) {
                    const size_t j = static_cast<size_t>(cand - 1 - base_);
                    const size_t dist = i - j;
                    if (dist == 0 || dist >= ZgfxDecoder::kHistorySize)
                        break;
                    const uint32_t len = match_len(j, i);
                    if (len > best_len + 1 || (len > best_len && dist < best_dist)) {
                        best_len = len;
                        best_dist = static_cast<uint32_t>(dist);
                    }
                    cand = prev_[j];
                }
            }
            if (best_len >= 3) {
                put_match(bw, best_dist, best_len);
                last_dist_ = best_dist;
                for (uint32_t k = 0; k < best_len; k++, i++)
                    insert(i);
            } else {
                put_literal(bw, w[i]);
                insert(i);
                i++;
            }
        }
        out.push_back(kComprTypeRdp8 | kPacketCompressed);
        Bytes bits = bw.finish();
        out.insert(out.end(), bits.begin(), bits.end());
    }
    // keep the window within the history size (with slack to avoid churn)
    if (window_.size() > 2 * ZgfxDecoder::kHistorySize) {
        const size_t drop = window_.size() - ZgfxDecoder::kHistorySize;
        window_.erase(window_.begin(), window_.begin() + static_cast<ptrdiff_t>(drop));
        prev_.erase(prev_.begin(), prev_.begin() + static_cast<ptrdiff_t>(drop));
        base_ += drop;
    }
    return out;
}

Bytes ZgfxEncoder::compress(ByteView data)
{
    Writer w;
    if (data.size() <= kMaxSegment) {
        w.u8(kSegmentedSingle);
        w.bytes(segment(data));
        return w.take();
    }
    std::vector<Bytes> segs;
    for (size_t off = 0; off < data.size(); off += kMaxSegment)
        segs.push_back(segment(data.subspan(off, std::min(kMaxSegment, data.size() - off))));
    w.u8(kSegmentedMultipart);
    w.u16le(static_cast<uint16_t>(segs.size()));
    w.u32le(static_cast<uint32_t>(data.size()));
    for (const auto& s : segs) {
        w.u32le(static_cast<uint32_t>(s.size()));
        w.bytes(s);
    }
    return w.take();
}

}  // namespace urdpc
