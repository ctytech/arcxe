// SPDX-License-Identifier: MIT
// ArcXe (2026-11-29): a fragment function with a barrier between its read and its write of a texture in a raster
// order group. ANGLE writes WebGL's pixel local storage so for a GPU without framebuffer fetch
// (simdgroup_barrier(mem_flags::mem_texture) around the write). The .ll beside this file is what Apple's compiler
// made of it (Metal 4.0, macOS 27.2): tools/metal/amt_family.m has the same function, family.raster_order.
#include <metal_stdlib>
using namespace metal;

struct Stacked { float4 pos [[position]]; };

fragment void fs_count_barrier(Stacked in [[stage_in]],
                               texture2d<uint, access::read_write> counts [[texture(0), raster_order_group(0)]])
{
    const uint2 at = uint2(in.pos.xy);
    const uint n = counts.read(at).x;
    simdgroup_barrier(mem_flags::mem_texture);
    counts.write(uint4(n * 3 + 1, 0, 0, 0), at);
    simdgroup_barrier(mem_flags::mem_texture);
}
