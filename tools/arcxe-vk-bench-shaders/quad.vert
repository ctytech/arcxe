#version 450
struct PerDraw {
    vec4 rect;
    vec4 color;
};
layout(set = 0, binding = 0) uniform UBO {
    PerDraw d;
} u;
layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_color;
void main() {
    uint vid = uint(gl_VertexIndex);
    vec2 c = vec2(float(vid & 1u), float((vid >> 1u) & 1u));
    gl_Position = vec4(u.d.rect.xy + c * u.d.rect.zw, 0.5, 1.0);
    out_uv = c;
    out_color = u.d.color;
}
