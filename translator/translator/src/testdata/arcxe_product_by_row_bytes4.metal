#include <metal_stdlib>
using namespace metal;

struct Shape { uint rows; uint cols; uint inner; uint a_row_bytes; uint b_row_bytes; uint c_row_bytes; float alpha; };

// c = alpha * a * b, the three matrices addressed by the bytes a row takes. A thread makes 4 columns of 8 rows:
// it walks b down four rows at a time, four floats of a row at once, and a along its rows.
kernel void product_by_row_bytes4(const device float *a, const device float *b, device float *c,
                                  constant Shape &s, uint2 gid [[thread_position_in_grid]])
{
    uint col0 = gid.x * 4, row0 = gid.y * 8;
    if (col0 + 3 >= s.cols || row0 + 7 >= s.rows) return;
    float4 acc[8];
    for (uint r = 0; r < 8; r++) acc[r] = float4(0);
    const device float *bp = b + col0;
    const device float *ap = (const device float *)((const device uchar *)a + row0 * s.a_row_bytes);
    uint k = 0;
    for (; k + 4 <= s.inner; k += 4) {
        const device uchar *bb = (const device uchar *)bp;
        float4 b0 = *(const device float4 *)bb;
        float4 b1 = *(const device float4 *)(bb + s.b_row_bytes);
        float4 b2 = *(const device float4 *)(bb + 2 * s.b_row_bytes);
        float4 b3 = *(const device float4 *)(bb + 3 * s.b_row_bytes);
        for (uint r = 0; r < 8; r++) {
            float4 av = *(const device float4 *)((const device uchar *)ap + r * s.a_row_bytes);
            acc[r] += av.x * b0 + av.y * b1 + av.z * b2 + av.w * b3;
        }
        bp = (const device float *)(bb + 4 * s.b_row_bytes);
        ap += 4;
    }
    for (; k < s.inner; k++) {
        float4 bv = *(const device float4 *)bp;
        for (uint r = 0; r < 8; r++)
            acc[r] += *(const device float *)((const device uchar *)ap + r * s.a_row_bytes) * bv;
        bp = (const device float *)((const device uchar *)bp + s.b_row_bytes);
        ap += 1;
    }
    device uchar *cp = (device uchar *)(c + col0) + row0 * s.c_row_bytes;
    for (uint r = 0; r < 8; r++) {
        *(device float4 *)cp = acc[r] * s.alpha;
        cp += s.c_row_bytes;
    }
}
