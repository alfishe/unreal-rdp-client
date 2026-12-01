// SPDX-License-Identifier: GPL-3.0-or-later
// Platforms without a hardware decoder of ours yet: the software one decodes.
#include "app/video_decoder.h"

namespace urdpc {

std::unique_ptr<VideoDecoder> make_platform_decoder(std::string* err, VideoRange)
{
    *err = "no hardware decoder on this platform yet";
    return nullptr;
}

}  // namespace urdpc
