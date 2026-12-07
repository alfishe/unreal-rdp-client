// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/clip_formats.h"

#include <algorithm>
#include <climits>
#include <cstring>

#include "stb_image.h"
#include "stb_image_write.h"

namespace urdpc {
namespace {

uint16_t rd16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
uint64_t rd64(const uint8_t* p) { return rd32(p) | (static_cast<uint64_t>(rd32(p + 4)) << 32); }
void put16(std::vector<uint8_t>* o, uint16_t v)
{
    o->push_back(static_cast<uint8_t>(v));
    o->push_back(static_cast<uint8_t>(v >> 8));
}
void put32(std::vector<uint8_t>* o, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        o->push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void put64(std::vector<uint8_t>* o, uint64_t v)
{
    put32(o, static_cast<uint32_t>(v));
    put32(o, static_cast<uint32_t>(v >> 32));
}

constexpr char32_t kReplacement = 0xFFFD;

void append_utf8(std::string* s, char32_t c)
{
    if (c < 0x80) {
        s->push_back(static_cast<char>(c));
    } else if (c < 0x800) {
        s->push_back(static_cast<char>(0xC0 | (c >> 6)));
        s->push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        s->push_back(static_cast<char>(0xE0 | (c >> 12)));
        s->push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        s->push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else {
        s->push_back(static_cast<char>(0xF0 | (c >> 18)));
        s->push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
        s->push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        s->push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
}

// The next code point of UTF-8 at s[*i], advancing *i; invalid sequences
// (overlong, surrogates, beyond U+10FFFF, truncated) give U+FFFD and
// advance by one byte.
char32_t next_utf8(std::string_view s, size_t* i)
{
    const auto b0 = static_cast<uint8_t>(s[*i]);
    if (b0 < 0x80) {
        ++*i;
        return b0;
    }
    int n;
    char32_t c, min;
    if ((b0 & 0xE0) == 0xC0) {
        n = 1;
        c = b0 & 0x1F;
        min = 0x80;
    } else if ((b0 & 0xF0) == 0xE0) {
        n = 2;
        c = b0 & 0x0F;
        min = 0x800;
    } else if ((b0 & 0xF8) == 0xF0) {
        n = 3;
        c = b0 & 0x07;
        min = 0x10000;
    } else {
        ++*i;
        return kReplacement;
    }
    if (s.size() - *i <= static_cast<size_t>(n)) {  // truncated
        ++*i;
        return kReplacement;
    }
    for (int k = 1; k <= n; k++) {
        const auto b = static_cast<uint8_t>(s[*i + k]);
        if ((b & 0xC0) != 0x80) {
            ++*i;
            return kReplacement;
        }
        c = (c << 6) | (b & 0x3F);
    }
    if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
        ++*i;
        return kReplacement;
    }
    *i += n + 1;
    return c;
}

void append_utf16(std::vector<uint8_t>* o, char32_t c)
{
    if (c >= 0x10000) {
        c -= 0x10000;
        put16(o, static_cast<uint16_t>(0xD800 | (c >> 10)));
        put16(o, static_cast<uint16_t>(0xDC00 | (c & 0x3FF)));
    } else {
        put16(o, static_cast<uint16_t>(c));
    }
}

// UTF-16LE code units [0, n) to UTF-8, stopping at a NUL
std::string utf16_to_utf8(const uint8_t* p, size_t n)
{
    std::string s;
    for (size_t i = 0; i < n; i++) {
        const uint16_t u = rd16(p + 2 * i);
        if (u == 0)
            break;
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < n) {
            const uint16_t l = rd16(p + 2 * (i + 1));
            if (l >= 0xDC00 && l <= 0xDFFF) {
                append_utf8(&s, 0x10000 + ((static_cast<char32_t>(u) - 0xD800) << 10) + (l - 0xDC00));
                i++;
                continue;
            }
        }
        append_utf8(&s, (u >= 0xD800 && u <= 0xDFFF) ? kReplacement : u);
    }
    return s;
}

std::string crlf_to_lf(std::string s)
{
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++)
        if (!(s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n'))
            o.push_back(s[i]);
    return o;
}

bool image_size_ok(uint64_t w, uint64_t h)
{
    return w > 0 && h > 0 && w <= kMaxImageSide && h <= kMaxImageSide && w * h <= kMaxImagePixels;
}

}  // namespace

const char* clip_kind_name(ClipKind k)
{
    switch (k) {
    case ClipKind::Text:
        return "text";
    case ClipKind::Html:
        return "html";
    case ClipKind::Rtf:
        return "rtf";
    case ClipKind::Image:
        return "image";
    case ClipKind::Files:
        return "files";
    }
    return "?";
}

// --- text ---

std::vector<uint8_t> clip_utf8_to_unicode_text(std::string_view utf8)
{
    std::vector<uint8_t> o;
    o.reserve(utf8.size() * 2 + 2);
    char32_t prev = 0;
    for (size_t i = 0; i < utf8.size();) {
        const char32_t c = next_utf8(utf8, &i);
        if (c == 0)
            break;
        if (c == '\n' && prev != '\r')
            put16(&o, '\r');
        append_utf16(&o, c);
        prev = c;
    }
    put16(&o, 0);
    return o;
}

std::string clip_unicode_text_to_utf8(const uint8_t* data, size_t size)
{
    return crlf_to_lf(utf16_to_utf8(data, size / 2));
}

std::string clip_ansi_text_to_utf8(const uint8_t* data, size_t size)
{
    std::string s;
    for (size_t i = 0; i < size && data[i]; i++)
        append_utf8(&s, data[i]);
    return crlf_to_lf(std::move(s));
}

std::string clip_valid_utf8(std::string_view in)
{
    std::string s;
    s.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        const char32_t c = next_utf8(in, &i);
        if (c)
            append_utf8(&s, c);
    }
    return s;
}

// --- HTML ---

std::string clip_html_to_cf_html(std::string_view html)
{
    static constexpr std::string_view kPre = "<html><body>\r\n<!--StartFragment-->";
    static constexpr std::string_view kPost = "<!--EndFragment-->\r\n</body>\r\n</html>";
    const std::string body = clip_valid_utf8(html);
    char head[160];
    // the header's length does not depend on the numbers (10 digits each)
    const int hl = std::snprintf(head, sizeof head,
                                 "Version:0.9\r\nStartHTML:%010u\r\nEndHTML:%010u\r\n"
                                 "StartFragment:%010u\r\nEndFragment:%010u\r\n",
                                 0u, 0u, 0u, 0u);
    const auto start_html = static_cast<uint32_t>(hl);
    const auto start_frag = static_cast<uint32_t>(start_html + kPre.size());
    const auto end_frag = static_cast<uint32_t>(start_frag + body.size());
    const auto end_html = static_cast<uint32_t>(end_frag + kPost.size());
    std::snprintf(head, sizeof head,
                  "Version:0.9\r\nStartHTML:%010u\r\nEndHTML:%010u\r\n"
                  "StartFragment:%010u\r\nEndFragment:%010u\r\n",
                  start_html, end_html, start_frag, end_frag);
    std::string o = head;
    o += kPre;
    o += body;
    o += kPost;
    return o;
}

std::optional<std::string> clip_cf_html_to_html(const uint8_t* data, size_t size)
{
    // the header: "Key:value" lines before the HTML
    const std::string_view all(reinterpret_cast<const char*>(data), size);
    long long start_html = -1, end_html = -1, start_frag = -1, end_frag = -1;
    bool any = false;
    size_t pos = 0;
    while (pos < all.size() && all[pos] != '<') {
        size_t eol = all.find_first_of("\r\n", pos);
        if (eol == std::string_view::npos)
            eol = all.size();
        const std::string_view line = all.substr(pos, eol - pos);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string_view key = line.substr(0, colon), val = line.substr(colon + 1);
            long long v = 0;
            bool neg = false, ok = !val.empty();
            size_t k = 0;
            if (ok && val[0] == '-') {
                neg = true;
                k = 1;
                ok = val.size() > 1;
            }
            for (; ok && k < val.size(); k++) {
                if (val[k] < '0' || val[k] > '9' || v > 1'000'000'000'000LL)
                    ok = false;
                else
                    v = v * 10 + (val[k] - '0');
            }
            if (ok) {
                if (neg)
                    v = -v;
                if (key == "StartHTML")
                    start_html = v, any = true;
                else if (key == "EndHTML")
                    end_html = v, any = true;
                else if (key == "StartFragment")
                    start_frag = v, any = true;
                else if (key == "EndFragment")
                    end_frag = v, any = true;
            }
        }
        pos = eol;
        while (pos < all.size() && (all[pos] == '\r' || all[pos] == '\n'))
            pos++;
    }
    if (!any)
        return std::nullopt;
    const auto in = [&](long long a, long long b) {
        return a >= 0 && b >= a && static_cast<unsigned long long>(b) <= size;
    };
    std::string_view html;
    if (in(start_frag, end_frag))
        html = all.substr(static_cast<size_t>(start_frag), static_cast<size_t>(end_frag - start_frag));
    else if (in(start_html, end_html))
        html = all.substr(static_cast<size_t>(start_html), static_cast<size_t>(end_html - start_html));
    else
        return std::nullopt;
    return clip_valid_utf8(html);
}

// --- images ---

namespace {

struct Channel
{
    uint32_t mask = 0;
    int shift = 0;
    uint32_t max = 0;  // mask >> shift
};

// A contiguous mask; false if it has holes
bool make_channel(uint32_t mask, Channel* c)
{
    c->mask = mask;
    if (mask == 0)
        return true;
    int shift = 0;
    while (!((mask >> shift) & 1))
        shift++;
    const uint32_t m = mask >> shift;
    if ((m & (m + 1)) != 0)
        return false;
    c->shift = shift;
    c->max = m;
    return true;
}

uint8_t channel_value(const Channel& c, uint32_t px)
{
    if (!c.mask)
        return 0;
    const uint32_t v = (px & c.mask) >> c.shift;
    return static_cast<uint8_t>((static_cast<uint64_t>(v) * 255 + c.max / 2) / c.max);
}

}  // namespace

std::optional<ClipImage> clip_dib_decode(const uint8_t* data, size_t size)
{
    if (!data || size < 40)
        return std::nullopt;
    const uint32_t hsize = rd32(data);
    if ((hsize != 40 && hsize != 52 && hsize != 56 && hsize != 108 && hsize != 124) || hsize > size)
        return std::nullopt;
    const auto width = static_cast<int32_t>(rd32(data + 4));
    const auto height = static_cast<int32_t>(rd32(data + 8));
    const uint16_t planes = rd16(data + 12), bpp = rd16(data + 14);
    const uint32_t compression = rd32(data + 16), clr_used = rd32(data + 32);
    if (planes != 1 || width <= 0 || height == 0 || height == INT32_MIN)
        return std::nullopt;
    const uint32_t w = static_cast<uint32_t>(width);
    // the sign from the raw bits: MSVC 14.44 /O2 (VS 2022) lost "height < 0"
    // in the row loop and drew top-down images upside down
    const bool top_down = (rd32(data + 8) & 0x80000000u) != 0;
    const uint32_t h = top_down ? 0u - rd32(data + 8) : rd32(data + 8);
    if (!image_size_ok(w, h))
        return std::nullopt;
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)
        return std::nullopt;
    constexpr uint32_t kBiRgb = 0, kBiBitfields = 3, kBiAlphaBitfields = 6;
    if (compression != kBiRgb && compression != kBiBitfields && compression != kBiAlphaBitfields)
        return std::nullopt;
    const bool fields = compression != kBiRgb;
    if (fields && bpp != 16 && bpp != 32)
        return std::nullopt;

    size_t off = hsize;
    uint32_t rm = 0, gm = 0, bm = 0, am = 0;
    if (fields) {
        if (hsize >= 52) {
            rm = rd32(data + 40);
            gm = rd32(data + 44);
            bm = rd32(data + 48);
            if (hsize >= 56)
                am = rd32(data + 52);
        } else {
            const size_t n = compression == kBiAlphaBitfields ? 16 : 12;
            if (size - off < n)
                return std::nullopt;
            rm = rd32(data + off);
            gm = rd32(data + off + 4);
            bm = rd32(data + off + 8);
            if (n == 16)
                am = rd32(data + off + 12);
            off += n;
        }
    } else if (bpp == 16) {
        rm = 0x7C00, gm = 0x03E0, bm = 0x001F;
    } else if (bpp >= 24) {
        rm = 0xFF0000, gm = 0xFF00, bm = 0xFF;
        if (bpp == 32 && hsize >= 108)
            am = rd32(data + 52);  // V4/V5: the alpha mask counts with BI_RGB too
    }
    if (bpp == 16) {
        rm &= 0xFFFF, gm &= 0xFFFF, bm &= 0xFFFF, am &= 0xFFFF;
    }
    Channel cr, cg, cb, ca;
    if (!make_channel(rm, &cr) || !make_channel(gm, &cg) || !make_channel(bm, &cb) || !make_channel(am, &ca))
        return std::nullopt;

    // the colour table: the palette (up to 8 bits), or an optional one to skip
    std::vector<uint32_t> palette;
    if (bpp <= 8) {
        const uint32_t max = 1u << bpp;
        const uint32_t n = clr_used ? clr_used : max;
        if (n > max || size - off < static_cast<size_t>(n) * 4)
            return std::nullopt;
        for (uint32_t i = 0; i < n; i++)
            palette.push_back(rd32(data + off + 4 * i));
        off += static_cast<size_t>(n) * 4;
    } else if (clr_used) {
        if (clr_used > 256 || size - off < static_cast<size_t>(clr_used) * 4)
            return std::nullopt;
        off += static_cast<size_t>(clr_used) * 4;
    }

    const uint64_t stride = ((static_cast<uint64_t>(w) * bpp + 31) / 32) * 4;
    if (stride * h > size - off)
        return std::nullopt;
    ClipImage img;
    img.width = w;
    img.height = h;
    img.rgba.resize(static_cast<size_t>(w) * h * 4);
    bool any_alpha = false;
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t src_row = top_down ? y : h - 1 - y;
        const uint8_t* row = data + off + static_cast<size_t>(src_row) * stride;
        uint8_t* dst = img.rgba.data() + static_cast<size_t>(y) * w * 4;
        for (uint32_t x = 0; x < w; x++, dst += 4) {
            if (bpp <= 8) {
                const uint32_t bit = x * bpp;
                const uint32_t idx = (row[bit / 8] >> (8 - bpp - bit % 8)) & ((1u << bpp) - 1);
                const uint32_t q = idx < palette.size() ? palette[idx] : 0;
                dst[0] = static_cast<uint8_t>(q >> 16);
                dst[1] = static_cast<uint8_t>(q >> 8);
                dst[2] = static_cast<uint8_t>(q);
                dst[3] = 255;
                continue;
            }
            uint32_t px;
            if (bpp == 16)
                px = rd16(row + 2 * x);
            else if (bpp == 24)
                px = row[3 * x] | (row[3 * x + 1] << 8) | (static_cast<uint32_t>(row[3 * x + 2]) << 16);
            else
                px = rd32(row + 4 * x);
            dst[0] = channel_value(cr, px);
            dst[1] = channel_value(cg, px);
            dst[2] = channel_value(cb, px);
            dst[3] = ca.mask ? channel_value(ca, px) : 255;
            any_alpha |= ca.mask && dst[3] != 0;
        }
    }
    // an alpha channel of zeros: the sender did not fill it in
    if (ca.mask && !any_alpha)
        for (size_t i = 3; i < img.rgba.size(); i += 4)
            img.rgba[i] = 255;
    return img;
}

namespace {

bool image_ok(const ClipImage& img)
{
    return image_size_ok(img.width, img.height) &&
           img.rgba.size() == static_cast<size_t>(img.width) * img.height * 4;
}

void put_info_header(std::vector<uint8_t>* o, uint32_t hsize, const ClipImage& img, uint16_t bpp, uint32_t compression,
                     uint32_t image_bytes)
{
    put32(o, hsize);
    put32(o, img.width);
    put32(o, img.height);  // positive: bottom-up
    put16(o, 1);
    put16(o, bpp);
    put32(o, compression);
    put32(o, image_bytes);
    put32(o, 2835);  // 72 dpi
    put32(o, 2835);
    put32(o, 0);
    put32(o, 0);
}

}  // namespace

std::vector<uint8_t> clip_dib_encode(const ClipImage& img)
{
    if (!image_ok(img))
        return {};
    const size_t stride = ((static_cast<size_t>(img.width) * 24 + 31) / 32) * 4;
    std::vector<uint8_t> o;
    o.reserve(40 + stride * img.height);
    put_info_header(&o, 40, img, 24, 0, static_cast<uint32_t>(stride * img.height));
    for (uint32_t y = img.height; y-- > 0;) {
        const uint8_t* s = img.rgba.data() + static_cast<size_t>(y) * img.width * 4;
        size_t n = 0;
        for (uint32_t x = 0; x < img.width; x++, s += 4) {
            const uint32_t a = s[3];
            for (int c = 2; c >= 0; c--)  // B, G, R
                o.push_back(static_cast<uint8_t>((s[c] * a + 255 * (255 - a) + 127) / 255));
            n += 3;
        }
        for (; n < stride; n++)
            o.push_back(0);
    }
    return o;
}

std::vector<uint8_t> clip_dibv5_encode(const ClipImage& img)
{
    if (!image_ok(img))
        return {};
    const size_t bytes = static_cast<size_t>(img.width) * img.height * 4;
    std::vector<uint8_t> o;
    o.reserve(124 + bytes);
    put_info_header(&o, 124, img, 32, 3 /* BI_BITFIELDS */, static_cast<uint32_t>(bytes));
    put32(&o, 0x00FF0000);  // red
    put32(&o, 0x0000FF00);  // green
    put32(&o, 0x000000FF);  // blue
    put32(&o, 0xFF000000);  // alpha
    put32(&o, 0x73524742);  // LCS_sRGB
    o.insert(o.end(), 36 + 12, 0);  // endpoints, gamma
    put32(&o, 4);  // LCS_GM_IMAGES
    put32(&o, 0);  // profile data, size, reserved
    put32(&o, 0);
    put32(&o, 0);
    for (uint32_t y = img.height; y-- > 0;) {
        const uint8_t* s = img.rgba.data() + static_cast<size_t>(y) * img.width * 4;
        for (uint32_t x = 0; x < img.width; x++, s += 4) {
            o.push_back(s[2]);
            o.push_back(s[1]);
            o.push_back(s[0]);
            o.push_back(s[3]);
        }
    }
    return o;
}

std::optional<ClipImage> clip_image_file_decode(const uint8_t* data, size_t size)
{
    if (!data || size == 0 || size > static_cast<size_t>(INT_MAX))
        return std::nullopt;
    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(data, static_cast<int>(size), &w, &h, &comp) || !image_size_ok(w, h))
        return std::nullopt;
    stbi_uc* px = stbi_load_from_memory(data, static_cast<int>(size), &w, &h, &comp, 4);
    if (!px)
        return std::nullopt;
    std::optional<ClipImage> img;
    if (image_size_ok(w, h)) {
        img.emplace();
        img->width = static_cast<uint32_t>(w);
        img->height = static_cast<uint32_t>(h);
        img->rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
    }
    stbi_image_free(px);
    return img;
}

std::vector<uint8_t> clip_png_encode(const ClipImage& img)
{
    if (!image_ok(img))
        return {};
    std::vector<uint8_t> o;
    stbi_write_png_to_func(
        [](void* ctx, void* d, int n) {
            auto* v = static_cast<std::vector<uint8_t>*>(ctx);
            v->insert(v->end(), static_cast<uint8_t*>(d), static_cast<uint8_t*>(d) + n);
        },
        &o, static_cast<int>(img.width), static_cast<int>(img.height), 4, img.rgba.data(),
        static_cast<int>(img.width * 4));
    return o;
}

// --- files ---

namespace {

constexpr uint32_t kFdAttributes = 0x00000004;
constexpr uint32_t kFdWritesTime = 0x00000020;
constexpr uint32_t kFdFileSize = 0x00000040;
constexpr uint32_t kFdShowProgressUi = 0x00004000;
constexpr uint32_t kFdUnicode = 0x80000000;
constexpr uint32_t kFileAttributeDirectory = 0x10;
constexpr uint32_t kFileAttributeNormal = 0x80;
constexpr size_t kDescriptorSize = 592;
constexpr size_t kMaxPathUnits = 260;  // with the NUL

}  // namespace

std::optional<std::string> clip_safe_relative_path(std::string_view name)
{
    if (name.empty() || name.size() > 4096)
        return std::nullopt;
    std::string out;
    size_t start = 0;
    while (true) {
        size_t end = name.find_first_of("\\/", start);
        if (end == std::string_view::npos)
            end = name.size();
        const std::string_view c = name.substr(start, end - start);
        if (c.empty() || c == "." || c == ".." || c.size() > 255)
            return std::nullopt;
        for (const char ch : c) {
            const auto u = static_cast<uint8_t>(ch);
            if (u < 0x20 || u == 0x7F || ch == ':')
                return std::nullopt;
        }
        if (!out.empty())
            out.push_back('/');
        out.append(c);
        if (end == name.size())
            break;
        start = end + 1;
    }
    if (clip_valid_utf8(out) != out)
        return std::nullopt;
    return out;
}

uint64_t clip_unix_to_filetime(int64_t unix_seconds)
{
    constexpr int64_t kEpochDiff = 11644473600LL;
    if (unix_seconds < -kEpochDiff)
        return 0;
    const auto s = static_cast<uint64_t>(unix_seconds + kEpochDiff);
    if (s > UINT64_MAX / 10'000'000ULL)
        return UINT64_MAX;
    return s * 10'000'000ULL;
}

int64_t clip_filetime_to_unix(uint64_t filetime)
{
    return static_cast<int64_t>(filetime / 10'000'000ULL) - 11644473600LL;
}

std::optional<std::vector<uint8_t>> clip_file_group_encode(const std::vector<ClipFile>& files)
{
    if (files.size() > kMaxClipFiles)
        return std::nullopt;
    std::vector<uint8_t> o;
    o.reserve(4 + files.size() * kDescriptorSize);
    put32(&o, static_cast<uint32_t>(files.size()));
    for (const ClipFile& f : files) {
        const auto safe = clip_safe_relative_path(f.path);
        if (!safe)
            return std::nullopt;
        std::vector<uint8_t> name;
        for (size_t i = 0; i < safe->size();) {
            const char32_t c = next_utf8(*safe, &i);
            append_utf16(&name, c == '/' ? U'\\' : c);
        }
        if (name.size() / 2 >= kMaxPathUnits)
            return std::nullopt;
        const size_t at = o.size();
        put32(&o, kFdAttributes | kFdFileSize | kFdWritesTime | kFdShowProgressUi | kFdUnicode);
        o.insert(o.end(), 16 + 8 + 8, 0);  // clsid, sizel, pointl
        put32(&o, f.directory ? kFileAttributeDirectory : kFileAttributeNormal);
        put64(&o, 0);  // creation
        put64(&o, 0);  // last access
        put64(&o, f.write_time);
        const uint64_t size = f.directory ? 0 : f.size;
        put32(&o, static_cast<uint32_t>(size >> 32));
        put32(&o, static_cast<uint32_t>(size));
        o.insert(o.end(), name.begin(), name.end());
        o.resize(at + kDescriptorSize, 0);
    }
    return o;
}

std::optional<std::vector<ClipFile>> clip_file_group_decode(const uint8_t* data, size_t size)
{
    if (!data || size < 4)
        return std::nullopt;
    const uint32_t n = rd32(data);
    if (n > kMaxClipFiles || static_cast<uint64_t>(n) * kDescriptorSize > size - 4)
        return std::nullopt;
    std::vector<ClipFile> files;
    files.reserve(n);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* d = data + 4 + static_cast<size_t>(i) * kDescriptorSize;
        const uint32_t flags = rd32(d);
        const uint8_t* name = d + 72;
        size_t units = 0;
        while (units < kMaxPathUnits && rd16(name + 2 * units) != 0)
            units++;
        if (units == kMaxPathUnits)
            return std::nullopt;  // no NUL
        const auto safe = clip_safe_relative_path(utf16_to_utf8(name, units));
        if (!safe)
            return std::nullopt;
        ClipFile f;
        f.path = *safe;
        f.directory = (flags & kFdAttributes) && (rd32(d + 36) & kFileAttributeDirectory);
        if ((flags & kFdFileSize) && !f.directory) {
            f.size = (static_cast<uint64_t>(rd32(d + 64)) << 32) | rd32(d + 68);
            f.has_size = true;
        }
        if (flags & kFdWritesTime)
            f.write_time = rd64(d + 56);
        files.push_back(std::move(f));
    }
    return files;
}

// --- URI lists ---

namespace {

int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

}  // namespace

std::vector<std::string> clip_parse_uri_list(std::string_view list)
{
    std::vector<std::string> paths;
    size_t pos = 0;
    while (pos < list.size()) {
        size_t eol = list.find('\n', pos);
        if (eol == std::string_view::npos)
            eol = list.size();
        std::string_view line = list.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == '\0'))
            line.remove_suffix(1);
        static constexpr std::string_view kScheme = "file://";
        if (line.substr(0, kScheme.size()) != kScheme)
            continue;  // comments, "copy"/"cut", other schemes
        line.remove_prefix(kScheme.size());
        const size_t slash = line.find('/');
        if (slash == std::string_view::npos)
            continue;
        const std::string_view host = line.substr(0, slash);
        if (!host.empty() && host != "localhost")
            continue;
        std::string path;
        bool ok = true;
        for (size_t i = slash; i < line.size() && ok; i++) {
            if (line[i] == '%') {
                const int hi = i + 2 < line.size() ? hex_value(line[i + 1]) : -1;
                const int lo = i + 2 < line.size() ? hex_value(line[i + 2]) : -1;
                if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) {
                    ok = false;
                    break;
                }
                path.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
            } else if (line[i] == '\0') {
                ok = false;  // no path holds a NUL
            } else {
                path.push_back(line[i]);
            }
        }
        if (ok && !path.empty())
            paths.push_back(std::move(path));
    }
    return paths;
}

std::string clip_file_uri(std::string_view absolute_path)
{
    static const char* kHex = "0123456789ABCDEF";
    std::string o = "file://";
    for (const char ch : absolute_path) {
        const auto c = static_cast<uint8_t>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
            c == '_' || c == '~' || c == '/') {
            o.push_back(ch);
        } else {
            o.push_back('%');
            o.push_back(kHex[c >> 4]);
            o.push_back(kHex[c & 15]);
        }
    }
    return o;
}

std::string clip_uri_list(const std::vector<std::string>& absolute_paths)
{
    std::string o;
    for (const auto& p : absolute_paths) {
        o += clip_file_uri(p);
        o += "\r\n";
    }
    return o;
}

std::string clip_gnome_copied_files(const std::vector<std::string>& absolute_paths)
{
    std::string o = "copy";
    for (const auto& p : absolute_paths) {
        o += '\n';
        o += clip_file_uri(p);
    }
    return o;
}

}  // namespace urdpc
