// SPDX-License-Identifier: GPL-3.0-or-later
// Linux's hardware decoders: NVIDIA's (NVDEC), else VA-API's (Intel, AMD),
// else none (the software one decodes). While the Vulkan presenter wants
// pictures on its device (vulkan_pictures.h), the decoder on that device's
// GPU first: on a laptop with two GPUs, VA-API's on the integrated one that
// presents rather than NVDEC's copying through memory.
#include "app/nvdec_decoder.h"
#include "app/vaapi_decoder.h"
#include "app/video_decoder.h"
#include "app/vulkan_pictures.h"

namespace urdpc {

namespace {

bool to_vulkan(const VideoDecoder& d)
{
    return d.name().find("to Vulkan") != std::string::npos;
}

}  // namespace

std::unique_ptr<VideoDecoder> make_platform_decoder(std::string* err, VideoRange range)
{
    std::string nv_err;
    auto nv = make_nvdec_decoder(&nv_err, range);
    if (nv && (!vk::gpu_pictures() || to_vulkan(*nv)))
        return nv;
    std::string va_err;
    auto va = make_vaapi_decoder(&va_err, range);
    if (va && (!nv || to_vulkan(*va)))
        return va;
    if (nv)
        return nv;
    *err = nv_err + "; " + va_err;
    return nullptr;
}

}  // namespace urdpc
