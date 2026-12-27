// SPDX-License-Identifier: GPL-3.0-or-later
// A rectangle from the vertex index (a strip of four), placed and textured by
// the push constants (vulkan_draw.cpp, struct Push).
#version 450

layout(push_constant) uniform Push
{
    vec4 dst;  // clip space: left, top, right, bottom
    vec4 src;  // texture coordinates: left, top, right, bottom
    vec4 m0;   // Y'CbCr to R'G'B': the columns (Y, Cb, Cr)
    vec4 m1;
    vec4 m2;
    vec4 off;  // xyz: the offset added first; w: the chroma's sampling point from the luma's, x
    vec4 lim;  // the last sample centres of the picture: luma xy, chroma zw
    vec4 tex;  // the texture's size in pixels; the filter's steepness, x and y
} pc;

layout(location = 0) out vec2 uv;

void main()
{
    vec2 t = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    gl_Position = vec4(mix(pc.dst.x, pc.dst.z, t.x), mix(pc.dst.y, pc.dst.w, t.y), 0, 1);
    uv = mix(pc.src.xy, pc.src.zw, t);
}
