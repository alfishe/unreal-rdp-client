// SPDX-License-Identifier: GPL-3.0-or-later
// How the platform's own presenter draws.
#pragma once

namespace urdpc {

// Layers hands the pictures to the system compositor as they are (it
// converts and scales them, no drawing here); Render draws them with the GPU
// API into the window's buffer (Metal on macOS). Auto: the platform's best.
enum class NativeMode { Auto, Layers, Render };

}  // namespace urdpc
