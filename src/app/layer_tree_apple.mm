// SPDX-License-Identifier: GPL-3.0-or-later
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>


#include "app/layer_tree_apple.h"

namespace urdpc {

namespace {

// a picture that is a layer's contents
struct Shown
{
    std::shared_ptr<void> picture;
    IOSurfaceRef surface = nullptr;  // the picture's
};

// only the matrix: the window server then converts with it and nothing else
// (an R'G'B' picture: no matrix either, it is shown as the render mode's
// drawable is, untagged)
void keep_matrix_only(CVPixelBufferRef pb, bool rgb)
{
    // the attachments read once: each check of an IOSurface buffer's
    // attachment after a change (the decoder's, in its own process, or our
    // removal) is a call into the kernel that reads them all again
    CFDictionaryRef all = CVBufferCopyAttachments(pb, kCVAttachmentMode_ShouldPropagate);
    auto has = [&](CFStringRef k) { return all && CFDictionaryContainsKey(all, k); };
    if (!rgb && !has(kCVImageBufferYCbCrMatrixKey))
        CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
    for (CFStringRef k : {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey,
                          kCVImageBufferGammaLevelKey, kCVImageBufferICCProfileKey,
                          kCVImageBufferCGColorSpaceKey})
        if (has(k))
            CVBufferRemoveAttachment(pb, k);
    if (all)
        CFRelease(all);
}

// the matrix known right: the rest removed without reading them first
void drop_colour(CVPixelBufferRef pb)
{
    for (CFStringRef k : {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey,
                          kCVImageBufferGammaLevelKey, kCVImageBufferICCProfileKey,
                          kCVImageBufferCGColorSpaceKey})
        CVBufferRemoveAttachment(pb, k);
}

}  // namespace

struct LayerTree::Impl
{
    CALayer* parent = nil;
    CALayer* root = nil;
    std::vector<CALayer*> layers;
    std::vector<Shown> shown;  // per layer
    std::vector<std::shared_ptr<void>> retired;  // replaced, until the commit

    void retire(Shown s)
    {
        if (s.picture)
            retired.push_back(std::move(s.picture));
    }
};

LayerTree::LayerTree(void* parent) : impl_(std::make_unique<Impl>())
{
    impl_->parent = (__bridge CALayer*)parent;
    impl_->root = [CALayer layer];
    // y down, as the desktop, whichever way the parent goes (a flipped
    // view's backing layer is flipped already)
    impl_->root.geometryFlipped = !impl_->parent.geometryFlipped;
    impl_->root.frame = impl_->parent.bounds;
    impl_->root.masksToBounds = YES;
    [impl_->parent addSublayer:impl_->root];
}

LayerTree::~LayerTree()
{
    [impl_->root removeFromSuperlayer];
}

size_t LayerTree::update(const std::vector<Layer>& layers, const Viewport& vp, float scale)
{
    Impl& m = *impl_;
    m.root.frame = m.parent.bounds;
    m.root.geometryFlipped = !m.parent.geometryFlipped;
    size_t n = 0, skipped = 0;
    for (const Layer& l : layers) {
        const bool rgb = l.picture.kind == DecodedPicture::Kind::BGRA;
        if ((l.picture.kind != DecodedPicture::Kind::CVPixelBuffer && !rgb) || !l.picture.width ||
            !l.picture.height) {
            skipped++;
            continue;
        }
        auto* pb = static_cast<CVPixelBufferRef>(l.picture.handle.get());
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);
        if (!surface) {
            skipped++;
            continue;
        }
        if (n == m.layers.size()) {
            CALayer* c = [CALayer layer];
            c.opaque = YES;
            c.contentsGravity = kCAGravityResize;
            [m.root addSublayer:c];
            m.layers.push_back(c);
            m.shown.emplace_back();
        }
        CALayer* c = m.layers[n];
        const float x0 = vp.to_drawable_x(static_cast<float>(l.x)) / scale;
        const float x1 = vp.to_drawable_x(static_cast<float>(l.x) + static_cast<float>(l.width)) / scale;
        const float y0 = vp.to_drawable_y(static_cast<float>(l.y)) / scale;
        const float y1 = vp.to_drawable_y(static_cast<float>(l.y) + static_cast<float>(l.height)) / scale;
        c.frame = CGRectMake(x0, y0, x1 - x0, y1 - y0);
        // of the buffer, which may be larger than the picture (the software
        // decoder's: whole macroblocks, the picture cropped from them)
        c.contentsRect = CGRectMake(0, 0, static_cast<double>(l.src_width) / static_cast<double>(CVPixelBufferGetWidth(pb)),
                                    static_cast<double>(l.src_height) / static_cast<double>(CVPixelBufferGetHeight(pb)));
        // Sharp has no filter here: main.cpp takes the render mode for it, and
        // layers asked for by name show the nearest pixel
        const float sx = static_cast<float>(l.width) * vp.scale_x() / static_cast<float>(l.src_width);
        const float sy = static_cast<float>(l.height) * vp.scale_y() / static_cast<float>(l.src_height);
        const bool nearest = std::min(sx, sy) > 1 - 1e-4f && filter_steepness(l.filter, std::max(sx, sy)) > 1;
        CALayerContentsFilter filter = nearest ? kCAFilterNearest : kCAFilterLinear;
        if (c.magnificationFilter != filter)
            c.magnificationFilter = filter;
        c.hidden = NO;
        if (m.shown[n].surface != surface) {
            if (l.picture.tags == DecodedPicture::Tags::Unknown)
                keep_matrix_only(pb, rgb);
            else if (l.picture.tags == DecodedPicture::Tags::Matrix)
                drop_colour(pb);
            c.contents = (__bridge id)surface;
            m.retire(std::exchange(m.shown[n], Shown{l.picture.handle, surface}));
        } else {
            // the same surface is the same picture: the one shown stays held,
            // so no decoder writes into it meanwhile
            m.shown[n].picture = l.picture.handle;
        }
        n++;
    }
    for (size_t i = n; i < m.layers.size(); i++) {
        if (m.shown[i].picture) {
            m.layers[i].contents = nil;
            m.layers[i].hidden = YES;
            m.retire(std::exchange(m.shown[i], Shown{}));
        }
    }
    return skipped;
}

void LayerTree::committed()
{
    impl_->retired.clear();
}

size_t LayerTree::retired() const
{
    return impl_->retired.size();
}

}  // namespace urdpc
