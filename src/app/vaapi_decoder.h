// SPDX-License-Identifier: GPL-3.0-or-later
// VA-API's hardware decoder on Linux (vaapi_decoder.cpp).
#pragma once

#include <memory>
#include <string>

#include "app/video_decoder.h"

namespace urdpc {

// Null with *err set where there is no libva or no GPU it decodes H.264 on
// (URDPC_NO_VAAPI: off, for A/B tests; URDPC_VA_DEVICE: the render node).
// The render nodes are scanned for one that decodes H.264, skipping
// nvidia-vaapi-driver's (VA-API over NVDEC): NVIDIA's GPUs are decoded with
// NVDEC itself (nvdec_decoder.cpp), and that layer hung in vaSyncSurface for
// good (0.0.8 on driver 580, a GTX 980 Ti; ffmpeg could not even create a
// decode context there). URDPC_VA_DEVICE takes any.
std::unique_ptr<VideoDecoder> make_vaapi_decoder(std::string* err, VideoRange range);

// VENDOR (vaQueryVendorString) is nvidia-vaapi-driver's
bool vaapi_is_nvdec_wrapper(const std::string& vendor);

}  // namespace urdpc
