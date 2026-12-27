// SPDX-License-Identifier: GPL-3.0-or-later
// The picture's planes to R'G'B': kind 0 NV12 (luma, interleaved chroma),
// 1 I420 (three planes), 2 B G R A. A texture larger than the picture (the
// decoder's, even sized) is never sampled beyond it: its edge repeats, as a
// texture's own edge does.
#version 450

layout(constant_id = 0) const int kind = 0;

layout(push_constant) uniform Push
{
    vec4 dst;
    vec4 src;
    vec4 m0;
    vec4 m1;
    vec4 m2;
    vec4 off;
    vec4 lim;
    vec4 tex;
} pc;

layout(set = 0, binding = 0) uniform sampler2D t0;  // luma; B G R A
layout(set = 0, binding = 1) uniform sampler2D t1;  // chroma (NV12), Cb (I420)
layout(set = 0, binding = 2) uniform sampler2D t2;  // Cr (I420)

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

vec4 rgb_of(float y, vec2 c)
{
    vec3 v = vec3(y, c.x, c.y) + pc.off.xyz;
    return vec4(clamp(pc.m0.xyz * v.x + pc.m1.xyz * v.y + pc.m2.xyz * v.z, 0.0, 1.0), 1);
}

// Where a coordinate in pixels is read (present/scale_filter.h,
// filter_position()): k 1 linear, from 1e6 the nearest pixel, between them
// nearest with its edges an output pixel wide
float filtered(float p, float k)
{
    if (k <= 1)
        return p;
    if (k >= 1e6)
        return floor(p + 1e-3) + 0.5;
    float edge = floor(p + 0.5);
    return edge + clamp((p - edge) * k, -0.5, 0.5);
}

void main()
{
    vec2 at = uv;
    if (pc.tex.z > 1 || pc.tex.w > 1)
        at = vec2(filtered(uv.x * pc.tex.x, pc.tex.z), filtered(uv.y * pc.tex.y, pc.tex.w)) / pc.tex.xy;
    vec2 luv = min(at, pc.lim.xy);
    vec2 cuv = min(at + vec2(pc.off.w, 0), pc.lim.zw);
    if (kind == 0)
        color = rgb_of(texture(t0, luv).r, texture(t1, cuv).rg);
    else if (kind == 1)
        color = rgb_of(texture(t0, luv).r, vec2(texture(t1, cuv).r, texture(t2, cuv).r));
    else
        color = vec4(texture(t0, luv).rgb, 1);
}
