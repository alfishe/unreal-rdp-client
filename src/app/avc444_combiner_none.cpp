// SPDX-License-Identifier: GPL-3.0-or-later
// No GPU combiner on this platform yet: the CPU one (avc444_combiner_cpu.cpp).
#include "app/avc444_combiner.h"

namespace urdpc {

std::unique_ptr<Avc444Combiner> make_avc444_combiner(std::string*)
{
    return make_cpu_avc444_combiner();
}

bool avc444_combiner_available()
{
    return true;
}

bool avc444_combiner_on_gpu()
{
    return false;
}

}  // namespace urdpc
