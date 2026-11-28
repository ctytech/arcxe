#version 450
// ArcXe's Metal driver: Metal's stencil resolve filter "the sample the depth resolve chose"
// (MTLMultisampleStencilResolveFilterDepthResolvedSample). Vulkan resolves depth and stencil each by a rule of its
// own and has none that ties the two. This runs after the program's pass, over the stencil resolve target alone:
// for each pixel it reads the samples' depths, finds the sample the depth filter takes (the smallest or the
// largest depth; the first of equals) and writes that sample's stencil value, as the stencil reference of a
// stencil test that always passes and replaces (VK_EXT_shader_stencil_export).
#extension GL_ARB_shader_stencil_export : require
#extension GL_EXT_samplerless_texture_functions : require
layout(set = 0, binding = 0) uniform texture2DMS depths;        // the pass's multisampled depth, as it was stored
layout(set = 0, binding = 1) uniform utexture2DMS stencils;     // and its stencil
layout(push_constant) uniform Params {
    int samples;
    int largest;        // 0: the depth filter is the minimum; else the maximum
} p;

void main()
{
    ivec2 at = ivec2(gl_FragCoord.xy);
    int pick = 0;
    float best = texelFetch(depths, at, 0).r;

    for (int s = 1; s < p.samples; s++) {
        float d = texelFetch(depths, at, s).r;

        if (p.largest != 0 ? d > best : d < best) {
            best = d;
            pick = s;
        }
    }
    gl_FragStencilRefARB = int(texelFetch(stencils, at, pick).r);
}
