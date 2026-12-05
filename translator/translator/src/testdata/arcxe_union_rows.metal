// ArcXe: test data of this project's own (translator/translator/tests/arcxe_compositor.rs), compiled by Apple's
// compiler into arcxe_union_rows.ll (tools/arcxe-xlate.m writes the text). A buffer's struct ends in a union whose
// first member begins with a float4, and the function reads the union's other member: three rows of halves that
// lie over that float4 and over the half4 behind it. Core Animation's functions for a device that has halves read
// a layer's colour matrix this way.
#include <metal_stdlib>
using namespace metal;

struct Uniform {
    float4 scale;
    union {
        struct { float4 params; half4 color; } gradient;
        struct { half4 rows[3]; } matrix;
    };
};

struct Varyings {
    float4 position [[position]];
    half4 color;
};

fragment half4 f_union_rows(Varyings in [[stage_in]], constant Uniform &u [[buffer(1)]])
{
    half3 v = u.matrix.rows[0].xyz * in.color.x + u.matrix.rows[1].xyz * in.color.y + u.matrix.rows[2].xyz * in.color.z;
    return half4(v, in.color.w);
}
