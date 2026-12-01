// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/flat_json.h"

#include <cstdint>
#include <cstdio>

#include "app/json.h"

namespace urdpc {

std::optional<FlatJson> parse_flat_json(const std::string& text)
{
    const auto j = parse_json(text);
    if (!j || j->type != Json::Type::Object)
        return std::nullopt;
    FlatJson v;
    for (const auto& [k, f] : j->fields) {
        if (f.type == Json::Type::String)
            v.strings[k] = f.s;
        else if (f.type == Json::Type::Bool)
            v.flags[k] = f.b;
        else
            return std::nullopt;
    }
    return v;
}

std::string json_quote(const std::string& s)
{
    std::string out = "\"";
    for (size_t i = 0; i < s.size(); i++) {
        const char c = s[i];
        const auto u = static_cast<unsigned char>(c);
        // U+2028 and U+2029 end lines in older JavaScript string literals
        if (u == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(s[i + 2]) | 1) == 0xA9) {
            out += static_cast<unsigned char>(s[i + 2]) == 0xA8 ? "\\u2028" : "\\u2029";
            i += 2;
            continue;
        }
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '<': out += "\\u003c"; break;  // no "</script>" inside a script element
        case '>': out += "\\u003e"; break;
        case '&': out += "\\u0026"; break;
        default:
            if (u < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", u);
                out += b;
            } else {
                out += c;
            }
        }
    }
    return out + "\"";
}

std::string to_json(const FlatJson& v)
{
    std::string out = "{";
    for (const auto& [k, s] : v.strings)
        out += (out.size() > 1 ? "," : "") + json_quote(k) + ":" + json_quote(s);
    for (const auto& [k, b] : v.flags)
        out += (out.size() > 1 ? "," : "") + json_quote(k) + ":" + (b ? "true" : "false");
    return out + "}";
}

}  // namespace urdpc
