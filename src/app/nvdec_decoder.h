// SPDX-License-Identifier: GPL-3.0-or-later
// NVIDIA's hardware decoder on Linux (nvdec_decoder.cpp).
#pragma once

#include <memory>
#include <string>

#include "app/video_decoder.h"

namespace urdpc {

// Null with *err set where there is no NVIDIA GPU or driver
// (URDPC_NO_NVDEC: off, for A/B tests).
std::unique_ptr<VideoDecoder> make_nvdec_decoder(std::string* err, VideoRange range);

}  // namespace urdpc
