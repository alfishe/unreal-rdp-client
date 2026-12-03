// SPDX-License-Identifier: GPL-3.0-or-later
// Windows' hardware decoder: D3D11VA (every GPU vendor), else none (the
// software one decodes).
#include "app/d3d11va_decoder.h"
#include "app/video_decoder.h"

namespace urdpc {

std::unique_ptr<VideoDecoder> make_platform_decoder(std::string* err, VideoRange range)
{
    return make_d3d11va_decoder(err, range);
}

}  // namespace urdpc
