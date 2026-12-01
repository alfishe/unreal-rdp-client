// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/buffer.h"

namespace urdpc {

std::u16string utf8_to_utf16(const std::string& s)
{
    std::u16string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0xFFFD;
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        if (len > 1) {
            if (i + len > s.size()) {
                len = 1;
            } else {
                uint32_t v = c & (0x7F >> len);
                bool good = true;
                for (size_t k = 1; k < len; k++) {
                    const auto cc = static_cast<uint8_t>(s[i + k]);
                    if ((cc & 0xC0) != 0x80) {
                        good = false;
                        break;
                    }
                    v = v << 6 | (cc & 0x3F);
                }
                static const uint32_t min_for_len[] = {0, 0, 0x80, 0x800, 0x10000};
                if (good && v >= min_for_len[len] && v <= 0x10FFFF && (v < 0xD800 || v > 0xDFFF))
                    cp = v;
                else
                    len = 1;
            }
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
        i += len;
    }
    return out;
}

void Writer::utf16(const std::string& s, bool terminate)
{
    for (char16_t c : utf8_to_utf16(s))
        u16le(static_cast<uint16_t>(c));
    if (terminate)
        u16le(0);
}

void Writer::utf16_fixed(const std::string& s, size_t chars)
{
    std::u16string w = utf8_to_utf16(s);
    if (chars == 0)
        return;
    if (w.size() > chars - 1)
        w.resize(chars - 1);
    for (char16_t c : w)
        u16le(static_cast<uint16_t>(c));
    zeros(2 * (chars - w.size()));
}

}  // namespace urdpc
