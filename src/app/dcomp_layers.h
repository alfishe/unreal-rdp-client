// SPDX-License-Identifier: GPL-3.0-or-later
// Decoded pictures as DirectComposition visuals over the window: the layers
// mode of the Windows presenter, what Core
// Animation layers are on macOS (layer_tree_apple.h). Each layer is a visual
// with a composition swap chain of its picture's size, placed and scaled by
// the visual's transform; the desktop window manager converts and scales as
// it composes, and where the display has overlay planes for NV12 it scans
// such a swap chain out itself (multiplane overlay, MPO).
//
// The hardware decoder's NV12 pictures are copied into NV12 swap chains
// (a copy on the GPU, no shader), their colour space the picture's matrix
// and range with H.264's left chroma siting. B G R A pictures on the GPU
// (AVC444's) are copied into B G R A swap chains; pictures in memory are
// drawn into those (d3d11_draw.h). Where the driver makes no NV12 swap chain
// the NV12 pictures are drawn so too. Under the layers a black backdrop.
//
// Called on one thread. Swap chains present without waiting (interval 0):
// the window manager takes the newest at its next composition.
#pragma once

#include "app/d3d11_device.h"  // windows.h first

#include <dxgi1_2.h>
#include <dxgicommon.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "present/picture.h"
#include "present/viewport.h"


namespace urdpc {

class D3d11Draw;

class DcompLayers
{
public:
    // over `hwnd` (its whole client area), on the shared device; `draw`
    // draws the pictures it does not copy (it outlives this)
    static std::unique_ptr<DcompLayers> make(const d3d11::Device& dev, HWND hwnd, D3d11Draw* draw, std::string* err);
    virtual ~DcompLayers() = default;

    // the layers placed by `vp` in the client area of `w` x `h` pixels: each
    // one's swap chain presented, the tree committed
    virtual bool update(const std::vector<Layer>& layers, const Viewport& vp, uint32_t w, uint32_t h) = 0;
    // the swap chain of the largest picture presented by the last update
    // (its frame statistics tell when that update reached the screen), and
    // its present count then; null before any
    virtual IDXGISwapChain1* primary(UINT* present_count) const = 0;
    // pictures left out (a kind neither copied nor drawn), in all
    virtual uint64_t skipped() const = 0;
    // what each layer's visual shows (tests): its swap chain's format (none:
    // DXGI_FORMAT_UNKNOWN), the picture's part, the visual's transform, the
    // colour space
    struct Shown
    {
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t w = 0, h = 0;
        Placement at;
        DXGI_COLOR_SPACE_TYPE space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    };
    virtual std::vector<Shown> shown() const = 0;
    // "layers n nv12 n" and the like, for the statistics
    virtual std::string stats_text() const = 0;
};

// Whether the display `hwnd` is on scans NV12 out on an overlay plane (the
// layers mode then spares the GPU a pass; without, it composes the layers).
bool nv12_overlays(const d3d11::Device& dev, HWND hwnd);

}  // namespace urdpc
