// SPDX-License-Identifier: GPL-3.0-or-later
// Windows' hardware decoder: Direct3D 11 video decoding (D3D11VA, DXVA's
// H.264 interface), whichever GPU the system's default adapter is (NVIDIA,
// AMD, Intel) (d3d11va_decoder.cpp).
#pragma once

#include <memory>
#include <string>

#include "app/video_decoder.h"

namespace urdpc {

// Null with *err set where the GPU (its driver) does not decode H.264 this
// way, or it is off (URDPC_NO_D3D11VA, for A/B tests): the software decoder
// decodes then.
std::unique_ptr<VideoDecoder> make_d3d11va_decoder(std::string* err, VideoRange range);

}  // namespace urdpc
