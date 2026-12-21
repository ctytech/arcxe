#version 450
layout(location = 0) in vec3 in_n;
layout(location = 0) out vec4 out_color;
void main() {
    out_color = vec4(in_n * 0.5 + 0.5, 1.0);
}
