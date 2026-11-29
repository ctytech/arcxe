// SPDX-License-Identifier: MIT
// ArcXe (2026-11-29): a fragment function that reads and writes a texture inside a raster order group, as a
// card without imageblocks has it (a Mac's): tools/metal/amt_family.m, family.raster_order. The .ll beside this
// file is what Apple's compiler made of it (Metal 4.0, macOS 27.2).
#include <metal_stdlib>
using namespace metal;
struct Stacked { float4 pos [[position]]; };
fragment void fs_count(Stacked in [[stage_in]],
                       texture2d<uint, access::read_write> counts [[texture(0), raster_order_group(0)]])
{
    const uint2 at = uint2(in.pos.xy);
    const uint n = counts.read(at).x;
    counts.write(uint4(n * 3 + 1, 0, 0, 0), at);
}
