// SPDX-License-Identifier: GPL-3.0-or-later
// JSON for the web pages and the settings files: objects, arrays, strings,
// integers, booleans and null. Numbers with a fraction or an exponent are
// refused (nothing here needs them), so are invalid UTF-8, nesting deeper
// than kMaxJsonDepth and texts over kMaxJsonBytes.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace urdpc {

constexpr size_t kMaxJsonDepth = 32;
constexpr size_t kMaxJsonBytes = 4u << 20;

struct Json
{
    enum class Type { Null, Bool, Int, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    int64_t i = 0;
    std::string s;
    std::vector<Json> items;                           // Array
    struct Field;
    std::vector<Field> fields;  // Object, in order; keys unique

    static Json boolean(bool v);
    static Json integer(int64_t v);
    static Json string(std::string v);
    static Json array();
    static Json object();

    // Object: the value of a key, null if missing or not an object
    const Json* get(std::string_view key) const;
    // Object: sets (replaces) a key; the value becomes an object first if it
    // was null
    Json& set(std::string_view key, Json v);
    // Typed reads of a key with a default for missing or other types
    std::string str(std::string_view key, std::string def = {}) const;
    bool flag(std::string_view key, bool def) const;
    std::optional<int64_t> num(std::string_view key) const;

    bool operator==(const Json& o) const;
};

struct Json::Field
{
    std::string first;  // the key
    Json second;
    bool operator==(const Field&) const = default;
};

std::optional<Json> parse_json(std::string_view text);
// Compact; strings as json_quote() writes them (safe inside <script>)
std::string to_json(const Json& v);

}  // namespace urdpc
