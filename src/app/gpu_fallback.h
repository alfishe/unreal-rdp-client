// SPDX-License-Identifier: GPL-3.0-or-later
// urdpc without the GPU after the GPU hung under its presenter (Linux).
//
// What hangs on the GPU cannot be freed (the driver waits for it at exit for
// good, or aborts), and nothing more can be shown through it. urdpc starts
// itself again instead (exec: the kernel drops the GPU's contexts with the
// old image) with the same arguments, decoding on the CPU and drawing with
// SDL's software renderer: the session goes on, the server keeps its
// desktop. The login goes over a pipe that only the new image inherits (no
// password on the command line or in the environment), the window's size
// and full screen in the environment.
#pragma once

#include <optional>
#include <string>

namespace urdpc {

struct GpuFallback
{
    std::string user;
    std::string password;
    int width = 0;  // the window in points, 0: as the options say
    int height = 0;
    bool fullscreen = false;
};

// The hand-over's bytes and back (exposed for the tests).
std::string gpu_fallback_encode(const GpuFallback& f);
std::optional<GpuFallback> gpu_fallback_decode(const std::string& s);

// Starts urdpc again without the GPU (this binary, `argv` as given to
// main). Returns only on failure (false); elsewhere than on Linux always.
bool gpu_fallback_restart(char** argv, const GpuFallback& f);

// In the new image: whether it runs without the GPU (also after take()).
bool gpu_fallback_active();
// In the new image: what the old one handed over, once (the pipe is read
// and closed, its environment variables removed; AVC444 is combined on the
// CPU from then on); null if none.
std::optional<GpuFallback> gpu_fallback_take();

}  // namespace urdpc
