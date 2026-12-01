// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/texture_cache.h"

#include <algorithm>

namespace urdpc {

void* TextureCache::get(const Key& key, const Create& create)
{
    if (key.surface != 0) {
        for (auto& e : entries_) {
            if (e.key == key) {
                e.used = present_;
                return e.texture;
            }
        }
    }
    void* t = create();
    if (!t)
        return nullptr;
    created_++;
    if (key.surface == 0) {
        transient_.push_back({key, t, present_});
        return t;
    }
    // A surface seen with another size or colour space: the old texture is
    // stale. It may still be on screen, so it ages out like any other.
    entries_.push_back({key, t, present_});
    trim();
    return t;
}

void TextureCache::presented()
{
    // Uncached textures drawn before the present that just happened are no
    // longer read.
    std::erase_if(transient_, [&](const Entry& e) {
        if (e.used == present_)
            return false;
        destroy_(e.texture);
        return true;
    });
    present_++;
    trim();
}

void TextureCache::trim()
{
    // Busy: used in the current present or the one before.
    auto busy = [&](const Entry& e) { return e.used + 1 >= present_; };
    std::erase_if(entries_, [&](const Entry& e) {
        if (busy(e) || present_ - e.used <= max_idle_)
            return false;
        destroy_(e.texture);
        return true;
    });
    while (entries_.size() > capacity_) {
        auto oldest = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
            if (!busy(*it) && (oldest == entries_.end() || it->used < oldest->used))
                oldest = it;
        if (oldest == entries_.end())
            break;  // all busy: over capacity until they age
        destroy_(oldest->texture);
        entries_.erase(oldest);
    }
}

void TextureCache::clear()
{
    for (auto& e : entries_)
        destroy_(e.texture);
    for (auto& e : transient_)
        destroy_(e.texture);
    entries_.clear();
    transient_.clear();
}

}  // namespace urdpc
