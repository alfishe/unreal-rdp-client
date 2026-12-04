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

void main()
{
    vec2 luv = min(uv, pc.lim.xy);
    vec2 cuv = min(uv + vec2(pc.off.w, 0), pc.lim.zw);
    if (kind == 0)
        color = rgb_of(texture(t0, luv).r, texture(t1, cuv).rg);
    else if (kind == 1)
        color = rgb_of(texture(t0, luv).r, vec2(texture(t1, cuv).r, texture(t2, cuv).r));
    else
        color = vec4(texture(t0, luv).rgb, 1);
}
