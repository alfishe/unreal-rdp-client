// SPDX-License-Identifier: GPL-3.0-or-later
// The smallest JSON the web UI needs: one object whose values are strings
// or booleans, in both directions.
#pragma once

#include <map>
#include <optional>
#include <string>

namespace urdpc {

struct FlatJson
{
    std::map<std::string, std::string> strings;
    std::map<std::string, bool> flags;
};

std::optional<FlatJson> parse_flat_json(const std::string& text);
std::string to_json(const FlatJson& v);
// a JSON string literal, quotes included; safe inside a <script> element
std::string json_quote(const std::string& s);

}  // namespace urdpc
