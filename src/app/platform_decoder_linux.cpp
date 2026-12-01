// SPDX-License-Identifier: GPL-3.0-or-later
// Linux's hardware decoders: NVIDIA's (NVDEC), else VA-API's (Intel, AMD),
// else none (the software one decodes).
#include "app/nvdec_decoder.h"
#include "app/vaapi_decoder.h"
#include "app/video_decoder.h"

namespace urdpc {

std::unique_ptr<VideoDecoder> make_platform_decoder(std::string* err, VideoRange range)
{
    std::string nv_err;
    if (auto d = make_nvdec_decoder(&nv_err, range))
        return d;
    std::string va_err;
    if (auto d = make_vaapi_decoder(&va_err, range))
        return d;
    *err = nv_err + "; " + va_err;
    return nullptr;
}

}  // namespace urdpc
