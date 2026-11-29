// SPDX-License-Identifier: MIT
// ArcXe (2026-11-29): a fragment function that gives its fragment's stencil reference: tools/metal/amt_family.m,
// family.stencil_feedback. The .ll beside this file is what Apple's compiler made of it (Metal 4.0, macOS 27.2).
#include <metal_stdlib>
using namespace metal;
struct Plain { float4 pos [[position]]; float2 uv; };
struct Stenciled { float4 color [[color(0)]]; uint ref [[stencil]]; };
fragment Stenciled fs_stencil(Plain in [[stage_in]])
{
    Stenciled o;
    o.color = float4(0, 0, 0, 1);
    o.ref = in.pos.x < 8.0 ? 5 : uint(in.pos.y) + 16;
    return o;
}
