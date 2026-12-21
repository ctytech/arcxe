#version 450
layout(location = 0) in vec3 in_pos;
layout(set = 0, binding = 0) uniform UBO {
    mat4 m;
} u;
layout(location = 0) out vec3 out_n;
void main() {
    gl_Position = u.m * vec4(in_pos, 1.0);
    out_n = normalize(in_pos);
}
