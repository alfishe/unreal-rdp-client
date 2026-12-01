// SPDX-License-Identifier: GPL-3.0-or-later
// The JSON of the web pages and the settings files: any text. Checks: what
// parses writes back to text that parses to the same value, written once
// more the same text; no "<" in it (it goes into a <script>); the profiles
// read from it check out and write back the same; the flat form agrees.
#include <string>
#include <string_view>

#include "app/flat_json.h"
#include "app/json.h"
#include "app/profiles.h"

using namespace urdpc;

#define MUST(c)               \
    do {                      \
        if (!(c))             \
            __builtin_trap(); \
    } while (0)

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    const auto v = parse_json(text);
    if (const auto flat = parse_flat_json(std::string(text))) {
        // a flat object is JSON too
        MUST(v && v->type == Json::Type::Object);
        MUST(parse_flat_json(to_json(*flat)));
    }
    if (!v)
        return 0;
    const std::string t = to_json(*v);
    MUST(t.find('<') == std::string::npos && t.find('>') == std::string::npos);
    const auto back = parse_json(t);
    MUST(back && *back == *v);
    MUST(to_json(*back) == t);

    std::string why;
    if (const auto p = profile_from_json(*v, &why)) {
        const auto again = profile_from_json(profile_to_json(*p), &why);
        MUST(again && *again == *p);
        MUST(!profile_args(*p).empty() && profile_args(*p).back()[0] != '-');
    } else {
        MUST(!why.empty());
    }
    std::vector<std::string> warnings;
    if (const auto l = profiles_from_json(*v, &warnings)) {
        MUST(l->profiles.size() <= kMaxProfiles);
        const auto again = profiles_from_json(profiles_to_json(*l), nullptr);
        MUST(again && again->profiles == l->profiles && again->view == l->view);
        const std::string id = l->new_id();
        MUST(!l->find(id));
    }
    return 0;
}
