// SPDX-License-Identifier: GPL-3.0-or-later
// Decoded pictures drawn with Direct3D 11 (the Windows presenter and its
// snapshots, d3d11_draw.cpp): the hardware decoder's NV12 textures as they
// are (two shader views, no copy), the software decoder's I420 and the CPU
// combine's B G R A loaded into textures once per picture; Y'CbCr converted
// to R'G'B' in the pixel shader with the picture's matrix and range
// (present/yuv_convert.h), the chroma sampled where H.264 sites it (left,
// with the even columns; centred between the rows). Checked against the
// CPU's conversion in tests/test_d3d11_draw.cpp.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "app/d3d11_device.h"
#include "present/picture.h"
#include "present/viewport.h"

namespace urdpc {

class D3d11Draw
{
public:
    // The shaders compiled (d3dcompiler_47.dll, part of Windows); null with
    // *err without it.
    static std::unique_ptr<D3d11Draw> make(ID3D11Device* dev, ID3D11DeviceContext* ctx, std::string* err);
    virtual ~D3d11Draw() = default;

    // The layers, placed by `vp`, over black into `target` (B8G8R8A8, w x h).
    // Pictures it cannot draw are left out (counted in skipped()). The
    // pictures are kept until the next draw.
    virtual void draw(ID3D11RenderTargetView* target, uint32_t w, uint32_t h, const std::vector<Layer>& layers,
                      const Viewport& vp) = 0;
    virtual uint64_t skipped() const = 0;
    // textures made for pictures in memory, and held now (stats)
    virtual std::string stats_text() const = 0;
};

}  // namespace urdpc
