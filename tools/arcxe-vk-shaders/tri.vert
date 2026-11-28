#version 450
// arcxe-vk: a triangle whose corners carry a colour each (tools/arcxe-vk.c)
layout(location = 0) in vec2 pos;
layout(location = 1) in vec3 color;
layout(location = 0) out vec3 v_color;

void main()
{
    gl_Position = vec4(pos, 0.0, 1.0);
    v_color = color;
}
