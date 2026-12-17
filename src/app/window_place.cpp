// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/window_place.h"

#include <cmath>

#include "app/json.h"
#include "app/private_file.h"

namespace urdpc {

namespace {

constexpr size_t kMaxFile = 1 << 20;

Json load(const std::string& path)
{
    if (const auto text = read_file(path, kMaxFile))
        if (auto j = parse_json(*text); j && j->type == Json::Type::Object)
            return *j;
    return Json::object();
}

}  // namespace

std::optional<SavedPlace> PlaceStore::get(const std::string& key) const
{
    const Json all = load(path_);
    const Json* e = all.get(key);
    if (!e || e->type != Json::Type::Object)
        return std::nullopt;
    const auto x = e->num("x"), y = e->num("y"), w = e->num("w"), h = e->num("h");
    if (!x || !y || !w || !h)
        return std::nullopt;
    return SavedPlace{e->str("display"), {static_cast<double>(*x), static_cast<double>(*y), static_cast<double>(*w),
                                          static_cast<double>(*h)}};
}

bool PlaceStore::put(const std::string& key, const SavedPlace& p)
{
    Json all = load(path_);
    Json e = Json::object();
    e.set("display", Json::string(p.display));
    e.set("x", Json::integer(std::llround(p.rect.x)));
    e.set("y", Json::integer(std::llround(p.rect.y)));
    e.set("w", Json::integer(std::llround(p.rect.w)));
    e.set("h", Json::integer(std::llround(p.rect.h)));
    all.set(key, std::move(e));
    return write_private_file(path_, to_json(all));
}

}  // namespace urdpc
