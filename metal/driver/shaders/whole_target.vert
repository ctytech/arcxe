#version 450
// ArcXe's Metal driver: one triangle that covers the whole target, for the passes the driver makes of its own
// (stencil_pick.frag). Nothing is bound: the three corners come from the vertex's number.
void main()
{
    gl_Position = vec4(float((gl_VertexIndex << 1) & 2) * 2.0 - 1.0, float(gl_VertexIndex & 2) * 2.0 - 1.0, 0.0, 1.0);
}
