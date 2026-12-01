// SPDX-License-Identifier: GPL-3.0-or-later
// FFmpeg's H.264 decoder on the CPU: the shared library urdpc-lavc
// (3rdparty/ffmpeg, LGPL, built with the client) loaded at run time through
// its own small interface (src/lavc/lavc_shim.h). Faster than OpenH264 (on
// one core about 1.5 times, and it decodes a picture's slices on several),
// so the software decoder of choice where the library is; OpenH264 where it
// is not.
//
// The library is looked for next to the executable (in a macOS bundle also
// in Contents/Frameworks), or where URDPC_LAVC_LIB says.
// URDPC_NO_LAVC=1: not used (A/B, OpenH264 then). URDPC_LAVC_THREADS: slice
// threads (default one per core, at most 8; 1: none).
#pragma once

#include <memory>
#include <string>

#include "app/video_decoder.h"

namespace urdpc {

// Null with *err set if the library is not there or will not open.
std::unique_ptr<VideoDecoder> make_lavc_decoder(std::string* err, VideoRange range = VideoRange::Auto);

}  // namespace urdpc
