// ArcXe: test data of this project's own (translator/translator/tests/arcxe_min_lod.rs), compiled by Apple's
// compiler into arcxe_min_lod_*.ll, a file for each function (tools/arcxe-xlate.m writes the text). Samples that
// name a least level of detail, min_lod_clamp(), in each way a sample without gradients can: alone, with a bias and
// an offset, in a comparison, and in a stage that has no derivatives.
#include <metal_stdlib>
using namespace metal;

struct Varyings {
    float4 position [[position]];
    float2 uv;
};

fragment float4 f_min_lod(Varyings in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
                          constant float &least [[buffer(0)]])
{
    return t.sample(s, in.uv, min_lod_clamp(least));
}

fragment float4 f_min_lod_bias_offset(Varyings in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]])
{
    return t.sample(s, in.uv, bias(0.5f), min_lod_clamp(2.0f), int2(1, 0));
}

fragment float4 f_min_lod_compare(Varyings in [[stage_in]], depth2d<float> t [[texture(0)]], sampler s [[sampler(0)]])
{
    return float4(t.sample_compare(s, in.uv, 0.5f, min_lod_clamp(2.0f)));
}

struct Corner {
    float4 position [[position]];
    float4 color;
};

vertex Corner v_min_lod(uint vid [[vertex_id]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]])
{
    Corner out;
    out.position = float4(float(vid & 1u), float(vid >> 1u), 0.0f, 1.0f);
    out.color = t.sample(s, float2(0.5f), min_lod_clamp(2.0f));
    return out;
}
