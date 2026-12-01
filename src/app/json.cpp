// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/json.h"

#include <set>

#include "app/flat_json.h"  // json_quote

namespace urdpc {

namespace {

struct Parser
{
    std::string_view s;
    size_t i = 0;
    size_t depth = 0;

    void ws()
    {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
            i++;
    }
    bool eat(char c)
    {
        ws();
        if (i < s.size() && s[i] == c) {
            i++;
            return true;
        }
        return false;
    }
    bool hex4(uint32_t* v)
    {
        if (i + 4 > s.size())
            return false;
        *v = 0;
        for (int k = 0; k < 4; k++) {
            const char c = s[i++];
            *v <<= 4;
            if (c >= '0' && c <= '9')
                *v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                *v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                *v |= static_cast<uint32_t>(c - 'A' + 10);
            else
                return false;
        }
        return true;
    }
    static void utf8(uint32_t cp, std::string* out)
    {
        if (cp < 0x80) {
            *out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            *out += static_cast<char>(0xC0 | (cp >> 6));
            *out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            *out += static_cast<char>(0xE0 | (cp >> 12));
            *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            *out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            *out += static_cast<char>(0xF0 | (cp >> 18));
            *out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            *out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool string(std::string* out)
    {
        ws();
        if (i >= s.size() || s[i] != '"')
            return false;
        i++;
        while (i < s.size()) {
            const char c = s[i++];
            if (c == '"')
                return true;
            if (static_cast<unsigned char>(c) < 0x20)
                return false;
            if (c != '\\') {
                // a whole UTF-8 sequence, checked
                const auto u = static_cast<unsigned char>(c);
                size_t more = 0;
                uint32_t cp = 0;
                if (u < 0x80) {
                    *out += c;
                    continue;
                } else if (u >= 0xC2 && u < 0xE0) {
                    more = 1;
                    cp = u & 0x1F;
                } else if (u >= 0xE0 && u < 0xF0) {
                    more = 2;
                    cp = u & 0x0F;
                } else if (u >= 0xF0 && u < 0xF5) {
                    more = 3;
                    cp = u & 0x07;
                } else {
                    return false;
                }
                if (i + more > s.size())
                    return false;
                for (size_t k = 0; k < more; k++) {
                    const auto t = static_cast<unsigned char>(s[i + k]);
                    if ((t & 0xC0) != 0x80)
                        return false;
                    cp = (cp << 6) | (t & 0x3F);
                }
                // overlong, surrogates, past U+10FFFF
                if ((more == 2 && cp < 0x800) || (more == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
                    (cp >= 0xD800 && cp < 0xE000))
                    return false;
                out->append(s.substr(i - 1, more + 1));
                i += more;
                continue;
            }
            if (i >= s.size())
                return false;
            switch (s[i++]) {
            case '"': *out += '"'; break;
            case '\\': *out += '\\'; break;
            case '/': *out += '/'; break;
            case 'b': *out += '\b'; break;
            case 'f': *out += '\f'; break;
            case 'n': *out += '\n'; break;
            case 'r': *out += '\r'; break;
            case 't': *out += '\t'; break;
            case 'u': {
                uint32_t cp = 0;
                if (!hex4(&cp))
                    return false;
                if (cp >= 0xD800 && cp < 0xDC00) {
                    uint32_t lo = 0;
                    if (i + 2 > s.size() || s[i] != '\\' || s[i + 1] != 'u')
                        return false;
                    i += 2;
                    if (!hex4(&lo) || lo < 0xDC00 || lo >= 0xE000)
                        return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp < 0xE000) {
                    return false;
                }
                utf8(cp, out);
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    // word() and integer() start where value() stopped: at its first character
    bool word(std::string_view w)
    {
        if (s.substr(i, w.size()) != w)
            return false;
        i += w.size();
        return true;
    }
    bool integer(int64_t* v)
    {
        const bool neg = s[i] == '-';
        if (neg)
            i++;
        if (i >= s.size() || s[i] < '0' || s[i] > '9')
            return false;
        if (s[i] == '0' && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9')
            return false;  // no leading zeros
        uint64_t m = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            const auto d = static_cast<uint64_t>(s[i++] - '0');
            if (m > (uint64_t(INT64_MAX) + (neg ? 1 : 0) - d) / 10)
                return false;
            m = m * 10 + d;
        }
        // a fraction or exponent is left behind, where no JSON may follow
        *v = neg ? static_cast<int64_t>(0 - m) : static_cast<int64_t>(m);
        return true;
    }
    bool value(Json* v)
    {
        ws();
        if (i >= s.size())
            return false;
        const char c = s[i];
        if (c == '"') {
            v->type = Json::Type::String;
            return string(&v->s);
        }
        if (c == '{' || c == '[') {
            if (++depth > kMaxJsonDepth)
                return false;
            i++;
            const char close = c == '{' ? '}' : ']';
            v->type = c == '{' ? Json::Type::Object : Json::Type::Array;
            std::set<std::string> keys;  // decoded: "\u0061" is "a"
            if (!eat(close)) {
                do {
                    Json item;
                    if (c == '{') {
                        std::string key;
                        if (!string(&key) || !keys.insert(key).second || !eat(':') || !value(&item))
                            return false;
                        v->fields.push_back({std::move(key), std::move(item)});
                    } else {
                        if (!value(&item))
                            return false;
                        v->items.push_back(std::move(item));
                    }
                } while (eat(','));
                if (!eat(close))
                    return false;
            }
            depth--;
            return true;
        }
        if (word("true")) {
            *v = Json::boolean(true);
            return true;
        }
        if (word("false")) {
            *v = Json::boolean(false);
            return true;
        }
        if (word("null")) {
            *v = Json{};
            return true;
        }
        v->type = Json::Type::Int;
        return integer(&v->i);
    }
};

}  // namespace

Json Json::boolean(bool v)
{
    Json j;
    j.type = Type::Bool;
    j.b = v;
    return j;
}

Json Json::integer(int64_t v)
{
    Json j;
    j.type = Type::Int;
    j.i = v;
    return j;
}

Json Json::string(std::string v)
{
    Json j;
    j.type = Type::String;
    j.s = std::move(v);
    return j;
}

Json Json::array()
{
    Json j;
    j.type = Type::Array;
    return j;
}

Json Json::object()
{
    Json j;
    j.type = Type::Object;
    return j;
}

const Json* Json::get(std::string_view key) const
{
    if (type != Type::Object)
        return nullptr;
    for (const auto& [k, v] : fields)
        if (k == key)
            return &v;
    return nullptr;
}

Json& Json::set(std::string_view key, Json v)
{
    if (type == Type::Null)
        type = Type::Object;
    for (auto& [k, old] : fields)
        if (k == key) {
            old = std::move(v);
            return old;
        }
    fields.push_back({std::string(key), std::move(v)});
    return fields.back().second;
}

std::string Json::str(std::string_view key, std::string def) const
{
    const Json* v = get(key);
    return v && v->type == Type::String ? v->s : def;
}

bool Json::flag(std::string_view key, bool def) const
{
    const Json* v = get(key);
    return v && v->type == Type::Bool ? v->b : def;
}

std::optional<int64_t> Json::num(std::string_view key) const
{
    const Json* v = get(key);
    if (!v || v->type != Type::Int)
        return std::nullopt;
    return v->i;
}

bool Json::operator==(const Json& o) const
{
    if (type != o.type)
        return false;
    switch (type) {
    case Type::Null: return true;
    case Type::Bool: return b == o.b;
    case Type::Int: return i == o.i;
    case Type::String: return s == o.s;
    case Type::Array: return items == o.items;
    case Type::Object: return fields == o.fields;
    }
    return false;
}

std::optional<Json> parse_json(std::string_view text)
{
    if (text.size() > kMaxJsonBytes)
        return std::nullopt;
    Parser p{text};
    Json v;
    if (!p.value(&v))
        return std::nullopt;
    p.ws();
    if (p.i != text.size())
        return std::nullopt;
    return v;
}

namespace {

void write(const Json& v, std::string* out)
{
    switch (v.type) {
    case Json::Type::Null: *out += "null"; break;
    case Json::Type::Bool: *out += v.b ? "true" : "false"; break;
    case Json::Type::Int: *out += std::to_string(v.i); break;
    case Json::Type::String: *out += json_quote(v.s); break;
    case Json::Type::Array:
        *out += '[';
        for (size_t k = 0; k < v.items.size(); k++) {
            if (k)
                *out += ',';
            write(v.items[k], out);
        }
        *out += ']';
        break;
    case Json::Type::Object:
        *out += '{';
        for (size_t k = 0; k < v.fields.size(); k++) {
            if (k)
                *out += ',';
            *out += json_quote(v.fields[k].first);
            *out += ':';
            write(v.fields[k].second, out);
        }
        *out += '}';
        break;
    }
}

}  // namespace

std::string to_json(const Json& v)
{
    std::string out;
    write(v, &out);
    return out;
}

}  // namespace urdpc
