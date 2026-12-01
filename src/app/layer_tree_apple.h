// SPDX-License-Identifier: GPL-3.0-or-later
// Decoded pictures as Core Animation layers:
// each picture's IOSurface is a layer's contents, and the window server
// converts it to RGB and scales it as it composes the window. Nothing of the
// picture is copied or drawn by this process.
//
// The pictures keep only their Y'CbCr matrix as colour attachment: with
// primaries and a transfer function the window server converts the colours,
// without the matrix it takes BT.601. What it then shows is what the Metal
// presenter's shader gives (tests/test_layer_tree.mm).
//
// A picture replaced in a layer is let go once the transaction that replaced
// it is committed. Its surface is still on screen until the window server
// takes the new one, but the window server holds the surface's use count
// meanwhile, and a CVPixelBufferPool (the hardware decoder's) does not hand
// out a surface in use (tests/test_layer_tree.mm checks both): the decoder
// cannot write into it while it is shown.
#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "present/picture.h"
#include "present/viewport.h"

namespace urdpc {

class LayerTree
{
public:
    // `parent`: a CALayer (bridged); the tree's root layer is added to it
    // and covers it. Call everything on one thread, in a CATransaction.
    explicit LayerTree(void* parent);
    ~LayerTree();
    LayerTree(const LayerTree&) = delete;
    LayerTree& operator=(const LayerTree&) = delete;

    // The layers' pictures placed by `vp` (drawable pixels), `scale` drawable
    // pixels per point of the parent. Pictures that are not IOSurfaces are
    // left out; returns how many were.
    size_t update(const std::vector<Layer>& layers, const Viewport& vp, float scale);
    // Lets go of the pictures replaced. After the transaction is committed.
    void committed();
    // replaced pictures still held
    size_t retired() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace urdpc
