// SPDX-License-Identifier: GPL-3.0-or-later
// No system surfaces for the software decoder here (yet): it keeps its I420
// pictures.
#include "app/sw_surfaces.h"

namespace urdpc::sw_surfaces {

bool available() { return false; }
Allocator* make_allocator() { return nullptr; }
void destroy(Allocator*) {}
void set_full_range(Allocator*, bool) {}
void* alloc(void*, int32_t, int32_t, int32_t, int32_t, size_t, void**) { return nullptr; }
void free(void*, void*) {}
void* finish(void*, const uint8_t*, const uint8_t*, int, uint32_t, uint32_t, bool, bool) { return nullptr; }
bool in_use(void*) { return false; }
uint64_t surface_id(void*) { return 0; }
void* copy(Allocator*, const uint8_t* const[3], const int[3], uint32_t, uint32_t, bool, bool, uint64_t*) { return nullptr; }
void release(void*) {}

}  // namespace urdpc::sw_surfaces
