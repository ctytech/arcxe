#include <metal_stdlib>
using namespace metal;
struct MOut { float4 position [[position]]; };
vertex MOut mlib_vs(uint vid [[vertex_id]])
{
    float2 p = float2(float((vid << 1) & 2), float(vid & 2));
    MOut o;
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}
fragment float4 mlib_fs(MOut in [[stage_in]], constant float4 &color [[buffer(0)]])
{
    return color;
}
kernel void mlib_kernel(device uint *out [[buffer(0)]], uint gid [[thread_position_in_grid]])
{
    out[gid] = gid * 2654435761u + 7;
}
