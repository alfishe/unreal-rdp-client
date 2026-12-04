// SPDX-License-Identifier: GPL-3.0-or-later
// The AVC444 combiner's (avc444_combiner_vulkan.cpp) one triangle that
// covers the output.
#version 450

void main()
{
    vec2 t = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(t * 2 - 1, 0, 1);
}
