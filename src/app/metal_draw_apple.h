// SPDX-License-Identifier: GPL-3.0-or-later
// Decoded pictures drawn with Metal (the macOS presenter's render mode and
// its snapshots): each CVPixelBuffer's two NV12 planes as textures through a
// CVMetalTextureCache (no copy), converted to RGB in the fragment shader with
// the picture's matrix and range, the chroma sampled where the stream sites
// it (H.264's default: left, with the even columns). What it draws is checked
// against a reference in tests/test_present_pictures.mm, as the layers
// mode's pictures are.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "present/picture.h"
#include "present/viewport.h"

namespace urdpc {

class MetalDraw
{
public:
    // `device`: an id<MTLDevice> (bridged). Null with *err if the shaders or
    // the texture cache cannot be made.
    static std::unique_ptr<MetalDraw> make(void* device, std::string* err);
    virtual ~MetalDraw() = default;

    // Encodes the layers, placed by `vp`, over black into `target` (an
    // id<MTLTexture>, BGRA8) in `cb` (an id<MTLCommandBuffer>). The pictures
    // and their textures stay alive in the returned handle: keep it until the
    // command buffer is done. Pictures that are not CVPixelBuffers (NV12, or
    // BGRA: AVC444 combined) are left out.
    virtual std::shared_ptr<void> draw(void* cb, void* target, const std::vector<Layer>& layers, const Viewport& vp) = 0;
    // After committing: lets the texture cache recycle.
    virtual void flush() = 0;
};

}  // namespace urdpc
