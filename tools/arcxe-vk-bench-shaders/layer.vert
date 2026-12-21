#version 450
layout(set = 0, binding = 0) uniform UBO {
    vec4 depth_alpha;
} u;
layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_color;
void main() {
    uint vid = uint(gl_VertexIndex);
    vec2 c = vec2(float((vid << 1u) & 2u), float(vid & 2u));
    gl_Position = vec4(c * 2.0 - 1.0, u.depth_alpha.x, 1.0);
    out_uv = c * 4.0;
    out_color = vec4(1.0, 1.0, 1.0, u.depth_alpha.y);
}
