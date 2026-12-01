// SPDX-License-Identifier: GPL-3.0-or-later
// Renderer textures over decoder pictures, kept across frames.
//
// A hardware decoder writes into a small pool of surfaces and hands the same
// ones out again and again. A texture aliases a surface (no copy), so once
// made it shows whatever the decoder last wrote there: making it again for
// every frame only costs time. The cache keys textures by the identity of
// the surface. That identity cannot be reused for another surface while the
// texture exists, because the texture keeps its surface alive. A decoder
// that changes stream parameters makes new surfaces, so a surface keeps
// its format.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace urdpc {

class TextureCache
{
public:
    struct Key
    {
        uint64_t surface = 0;  // 0: unknown, never cached
        uint32_t width = 0;
        uint32_t height = 0;
        bool operator==(const Key&) const = default;
    };
    using Create = std::function<void*()>;
    using Destroy = std::function<void(void*)>;

    // Textures not used for max_idle presents are dropped (they keep their
    // surface, and its memory, alive). At most `capacity` are kept; textures
    // used in this or the previous present are never dropped, the GPU may
    // still read them.
    TextureCache(size_t capacity, uint64_t max_idle, Destroy destroy)
        : capacity_(capacity), max_idle_(max_idle), destroy_(std::move(destroy))
    {
    }
    ~TextureCache() { clear(); }
    TextureCache(const TextureCache&) = delete;
    TextureCache& operator=(const TextureCache&) = delete;

    // The texture for key, made with create() if there is none. Null if
    // create() fails. Uncached keys (surface 0) give a texture that lives
    // until the next present but one.
    void* get(const Key& key, const Create& create);
    // Call once per present, after drawing.
    void presented();
    void clear();

    size_t size() const { return entries_.size(); }
    uint64_t created() const { return created_; }

private:
    struct Entry
    {
        Key key;
        void* texture;
        uint64_t used;  // present number of the last use
    };
    void trim();

    size_t capacity_;
    uint64_t max_idle_;
    Destroy destroy_;
    std::vector<Entry> entries_;
    std::vector<Entry> transient_;  // uncached textures
    uint64_t present_ = 1;
    uint64_t created_ = 0;
};

}  // namespace urdpc
