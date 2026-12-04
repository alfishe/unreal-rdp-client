// SPDX-License-Identifier: GPL-3.0-or-later
// AVC444's two NV12 views to R'G'B' (avc444_combiner_vulkan.cpp), one pixel
// per invocation: its 2x2 block's chroma as the CPU combiner takes it
// (avc444_combiner_cpu.cpp: the same samples, the same bounds, from the
// views' sizes, not their images', which may be larger), then R'G'B'. The
// same as the Direct3D 11 shader (avc444_combiner_d3d11.cpp).
#version 450

layout(push_constant) uniform Push
{
    vec4 m0;  // Y'CbCr to R'G'B': the columns (Y, Cb, Cr) and the offset
    vec4 m1;
    vec4 m2;
    vec4 off;
    uint v2;            // 0: AVC444, 1: AVC444v2
    uint layout_width;  // W
    uint rev_filter;    // the reverse filter
    uint mask_cols;
    uint mask_rows;
    uint aw;  // the auxiliary view's size
    uint ah;
    uint pad;
} pc;

layout(set = 0, binding = 0) uniform sampler2D my;
layout(set = 0, binding = 1) uniform sampler2D mc;
layout(set = 0, binding = 2) uniform sampler2D ay;
layout(set = 0, binding = 3) uniform sampler2D ac;
layout(std430, set = 0, binding = 4) readonly buffer Mask
{
    uint fresh[];  // per 16x16 block, rows x cols
} mask;

layout(location = 0) out vec4 color;

int u8(float v)
{
    return int(round(v * 255.0));
}

float y_at(uint x, uint y)
{
    return texelFetch(ay, ivec2(x, y), 0).r;
}

// [MS-RDPEGFX] 3.3.8.3.2: the even/even sample from the average and the
// three others, where it changes the value by 30 or more
int rev(int avg, int b, int c, int d)
{
    const int r = clamp(4 * avg - b - c - d, 0, 255);
    return abs(r - avg) < 30 ? avg : r;
}

void main()
{
    const uvec2 at = uvec2(gl_FragCoord.xy);
    const uvec2 g = at / 2;
    const uint X = g.x * 2, Y = g.y * 2;
    const uint k = (at.x & 1) | ((at.y & 1) << 1);  // 00, 10, 01, 11
    const vec2 avgf = texelFetch(mc, ivec2(g), 0).rg;
    const ivec2 avg = ivec2(u8(avgf.x), u8(avgf.y));
    ivec2 c[4] = ivec2[4](avg, avg, avg, avg);
    const uint cw = (pc.aw + 1) / 2, ch = (pc.ah + 1) / 2;
    const uint bx = X / 16, by = Y / 16;
    if (bx < pc.mask_cols && by < pc.mask_rows && mask.fresh[by * pc.mask_cols + bx] != 0) {
        bool ok = false;
        if (pc.v2 == 0) {
            // 10 from the auxiliary chroma; 01 and 11 from the auxiliary Y row
            // that holds the odd 4:4:4 row Y+1: U in the first 8 of each 16, V
            // in the second
            const uint ru = 16 * (g.y / 8) + g.y % 8, rv = ru + 8;
            ok = g.y < ch && rv < pc.ah && g.x < cw && X + 1 < pc.aw;
            if (ok) {
                const vec2 a = texelFetch(ac, ivec2(g), 0).rg;
                c[1] = ivec2(u8(a.x), u8(a.y));
                c[2] = ivec2(u8(y_at(X, ru)), u8(y_at(X, rv)));
                c[3] = ivec2(u8(y_at(X + 1, ru)), u8(y_at(X + 1, rv)));
            }
        } else {
            // 10 and 11 from the auxiliary Y, U left and V right of W/2; 01
            // from the auxiliary chroma, U left and V right of W/4, in its U
            // plane for X % 4 == 0 and in its V plane for X % 4 == 2
            const uint hw = pc.layout_width / 2, qw = pc.layout_width / 4, q = g.x / 2;
            ok = Y + 1 < pc.ah && g.y < ch && hw + g.x < pc.aw && qw + q < cw;
            if (ok) {
                c[1] = ivec2(u8(y_at(g.x, Y)), u8(y_at(hw + g.x, Y)));
                c[3] = ivec2(u8(y_at(g.x, Y + 1)), u8(y_at(hw + g.x, Y + 1)));
                const vec2 cu = texelFetch(ac, ivec2(q, g.y), 0).rg, cv = texelFetch(ac, ivec2(qw + q, g.y), 0).rg;
                c[2] = (g.x % 2 == 0) ? ivec2(u8(cu.x), u8(cv.x)) : ivec2(u8(cu.y), u8(cv.y));
            }
        }
        if (ok && pc.rev_filter != 0)
            c[0] = ivec2(rev(c[0].x, c[1].x, c[2].x, c[3].x), rev(c[0].y, c[1].y, c[2].y, c[3].y));
    }
    const ivec2 mine = c[k];
    const vec3 v = vec3(texelFetch(my, ivec2(at), 0).r, mine.x / 255.0, mine.y / 255.0) + pc.off.xyz;
    color = vec4(clamp(pc.m0.xyz * v.x + pc.m1.xyz * v.y + pc.m2.xyz * v.z, 0.0, 1.0), 1);
}
